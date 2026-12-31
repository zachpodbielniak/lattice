/* lattice-gtk-emote.c - custom emoji inline in messages, and image pack actions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message with custom emoji (LATTICE_TEXT_STYLE_EMOTE runs from the
 * library's sanitizer) is drawn by LatticeGtkEmoteLabel: the library's
 * object markup in an ordinary label, a text-height square reserved for
 * each emoji, and a GtkPicture laid over it, filled from the run's
 * mxc:// image through the authenticated media path (decoded at that
 * size).  Rows without custom emoji keep the plain label.  Remote http(s) images never reach this code: the sanitizer
 * keeps mxc:// only.
 *
 * The sticker picker's pack headers get their actions here: publish a
 * local pack to the account or to the open room (the library refuses
 * without the power), and offer a room pack in every room.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* How tall a custom emoji is drawn inline, in pixels at 100 % zoom (about text height). */
#define EMOTE_INLINE_SIZE (20)

/* ── the larger emoji on hovering ────────────────────────────────────── */

/* what a widget's tooltip shows larger */
typedef struct
{
	LatticeGtkBackend *backend;
	gchar             *image;   /* a custom emoji's mxc://, or NULL */
	gchar             *emoji;   /* else the emoji itself */
	GtkWidget         *shown;   /* the tooltip's content once asked for, ref */
	gint               size;    /* the size it was made for */
	LatticeChatController *controller;  /* with @reaction: says who reacted, ref */
	LatticeReaction   *reaction;    /* ref, or NULL: the tooltip's text is the name */
	gchar             *said;    /* what @shown says of it */
} Preview;

static void
preview_free(
	Preview *preview
){
	g_free(preview->image);
	g_free(preview->emoji);
	g_clear_object(&preview->shown);
	g_clear_object(&preview->controller);
	g_clear_object(&preview->reaction);
	g_free(preview->said);
	g_free(preview);
}

/* The emoji @size high, over its name; the first @bold bytes of that are bold. */
static GtkWidget *
preview_content(
	Preview     *preview,
	const gchar *name,
	gsize        bold,
	gint         size
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *label = gtk_label_new(name);

	if (preview->image != NULL)
		gtk_box_append(GTK_BOX(box), lattice_gtk_stickers_thumbnail(preview->backend, preview->image, size));
	else
	{
		GtkWidget *glyph = gtk_label_new(preview->emoji);
		PangoAttrList *attrs = pango_attr_list_new();

		/* a glyph is higher than its font size: about as high as a picture */
		pango_attr_list_insert(attrs, pango_attr_size_new_absolute(size * PANGO_SCALE * 4 / 5));
		gtk_label_set_attributes(GTK_LABEL(glyph), attrs);
		pango_attr_list_unref(attrs);
		gtk_box_append(GTK_BOX(box), glyph);
	}
	if (bold > 0)
	{
		/* an attribute, not markup: the names are strangers' text */
		PangoAttrList *attrs = pango_attr_list_new();
		PangoAttribute *weight = pango_attr_weight_new(PANGO_WEIGHT_BOLD);

		weight->end_index = (guint)bold;
		pango_attr_list_insert(attrs, weight);
		gtk_label_set_attributes(GTK_LABEL(label), attrs);
		pango_attr_list_unref(attrs);
	}
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_box_append(GTK_BOX(box), label);
	return box;
}

/* Asked at every move of the pointer: the content is made once, and only
 * then is the picture fetched. */
static gboolean
on_preview_tooltip(
	GtkWidget  *widget,
	gint        x,
	gint        y,
	gboolean    keyboard,
	GtkTooltip *tooltip,
	gpointer    user_data
){
	Preview *preview = user_data;
	g_autofree gchar *said = NULL;
	gsize bold = 0;
	gint size;

	(void)x;
	(void)y;
	(void)keyboard;
	if (preview->backend->app == NULL)
		return FALSE;
	size = (gint)lattice_config_get_int(lattice_app_get_config(preview->backend->app), "ui.emoji_preview_size");
	/* now, not when the row was made: names and packs come after it */
	if (preview->reaction != NULL)
		said = lattice_chat_controller_describe_reactors(preview->controller, preview->reaction, &bold);
	/* no larger emoji: the text alone, the tooltip's own unless it is of a reaction */
	if (size <= 0 || (preview->image == NULL && preview->emoji == NULL))
	{
		if (said == NULL)
			return FALSE;
		gtk_tooltip_set_text(tooltip, said);
		return TRUE;
	}
	size = lattice_gtk_zoom_px(preview->backend, size);
	if (preview->shown == NULL || preview->size != size || g_strcmp0(preview->said, said) != 0)
	{
		g_clear_object(&preview->shown);
		preview->shown = g_object_ref_sink(preview_content(preview, said != NULL ? said : gtk_widget_get_tooltip_text(widget),
		                                                   bold, size));
		preview->size = size;
		g_free(preview->said);
		preview->said = g_steal_pointer(&said);
	}
	gtk_tooltip_set_custom(tooltip, preview->shown);
	return TRUE;
}

static Preview *
set_preview(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	const gchar       *image,
	const gchar       *emoji,
	const gchar       *text
){
	Preview *preview = g_new0(Preview, 1);

	gtk_widget_set_tooltip_text(widget, text);
	preview->backend = self;
	preview->image = g_strdup(image);
	preview->emoji = g_strdup(emoji);
	g_object_set_data_full(G_OBJECT(widget), "lattice-emoji-preview", preview, (GDestroyNotify)preview_free);
	g_signal_connect(widget, "query-tooltip", G_CALLBACK(on_preview_tooltip), preview);
	return preview;
}

/*
 * lattice_gtk_emote_set_preview:
 * @self: the backend
 * @widget: a small emoji, or the button with one
 * @image: (nullable): a custom emoji's `mxc://` picture
 * @emoji: (nullable): without @image, the emoji itself
 * @name: its name, plain text
 *
 * Hovering over @widget shows the emoji ui.emoji_preview_size high with
 * @name under it.  @name is the tooltip's text as well, which is what a
 * finger held on it gets.  Once per widget.
 */
void
lattice_gtk_emote_set_preview(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	const gchar       *image,
	const gchar       *emoji,
	const gchar       *name
){
	g_return_if_fail(image != NULL || emoji != NULL);
	(void)set_preview(self, widget, image, emoji, name);
}

/*
 * lattice_gtk_emote_set_reaction_preview:
 * @chat: the conversation
 * @chip: the reaction's button
 * @reaction: the reaction
 *
 * As lattice_gtk_emote_set_preview(), with who reacted under the emoji
 * (lattice_chat_controller_describe_reactors()).  A key that is no emoji
 * has the text alone.
 */
void
lattice_gtk_emote_set_reaction_preview(
	LatticeGtkChat  *chat,
	GtkWidget       *chip,
	LatticeReaction *reaction
){
	const gchar *image = lattice_reaction_get_image(reaction);
	/* a key may be any text of a stranger: only an emoji is shown larger */
	g_autofree gchar *code = lattice_emoji_describe(lattice_reaction_get_key(reaction));
	g_autofree gchar *said = NULL;
	Preview *preview;

	if (chat->controller == NULL)
		return;
	said = lattice_chat_controller_describe_reactors(chat->controller, reaction, NULL);
	preview = set_preview(chat->backend, chip, image, code != NULL ? lattice_reaction_get_key(reaction) : NULL, said);
	preview->controller = g_object_ref(chat->controller);
	preview->reaction = g_object_ref(reaction);
}

/* The tooltip's text of a reaction as it is now, for a finger held on it. */
void
lattice_gtk_emote_refresh_tip(
	GtkWidget *chip
){
	Preview *preview = g_object_get_data(G_OBJECT(chip), "lattice-emoji-preview");
	g_autofree gchar *said = NULL;

	if (preview == NULL || preview->reaction == NULL)
		return;
	said = lattice_chat_controller_describe_reactors(preview->controller, preview->reaction, NULL);
	gtk_widget_set_tooltip_text(chip, said);
}

/* Whether @item's text has a custom emoji. */
gboolean
lattice_gtk_emote_present(
	LatticeTimelineItem *item
){
	LatticeRichText *rich;
	GListModel *spans;
	guint n;
	guint i;

	rich = lattice_timeline_item_get_rich_text(item);
	if (rich == NULL)
		return FALSE;
	spans = lattice_rich_text_get_spans(rich);
	n = g_list_model_get_n_items(spans);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);

		if ((lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_EMOTE) != 0)
			return TRUE;
	}
	return FALSE;
}

/*
 * LatticeGtkEmoteLabel: a body label with custom emoji drawn in it.
 *
 * The label shows the library's object markup
 * (lattice_rich_text_get_object_markup()), where each emoji is one
 * U+FFFC; a Pango shape attribute reserves a square of @size
 * for it, so wrapping and line height are the label's own.  The images
 * are child GtkPictures placed over those squares after the label is
 * allocated (pango_layout_index_to_pos()).  Measuring is the label's.
 */
#define LATTICE_TYPE_GTK_EMOTE_LABEL (lattice_gtk_emote_label_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkEmoteLabel, lattice_gtk_emote_label, LATTICE, GTK_EMOTE_LABEL, GtkWidget)

struct _LatticeGtkEmoteLabel
{
	GtkWidget  parent_instance;

	GtkWidget *label;
	GPtrArray *pictures;  /* GtkPicture, borrowed (children) */
	GArray    *indices;   /* gint: byte index of each U+FFFC in the label text */
	gint       size;      /* EMOTE_INLINE_SIZE, zoomed; a new zoom makes new rows */
};

G_DEFINE_FINAL_TYPE(LatticeGtkEmoteLabel, lattice_gtk_emote_label, GTK_TYPE_WIDGET)

static void
lattice_gtk_emote_label_dispose(
	GObject *object
){
	LatticeGtkEmoteLabel *self;
	GtkWidget *child;

	self = LATTICE_GTK_EMOTE_LABEL(object);
	while ((child = gtk_widget_get_first_child(GTK_WIDGET(self))) != NULL)
		gtk_widget_unparent(child);
	self->label = NULL;
	g_clear_pointer(&self->pictures, g_ptr_array_unref);
	g_clear_pointer(&self->indices, g_array_unref);
	G_OBJECT_CLASS(lattice_gtk_emote_label_parent_class)->dispose(object);
}

static GtkSizeRequestMode
lattice_gtk_emote_label_get_request_mode(
	GtkWidget *widget
){
	LatticeGtkEmoteLabel *self;

	self = LATTICE_GTK_EMOTE_LABEL(widget);
	return (self->label != NULL) ? gtk_widget_get_request_mode(self->label) : GTK_SIZE_REQUEST_CONSTANT_SIZE;
}

static void
lattice_gtk_emote_label_measure(
	GtkWidget      *widget,
	GtkOrientation  orientation,
	int             for_size,
	int            *minimum,
	int            *natural,
	int            *minimum_baseline,
	int            *natural_baseline
){
	LatticeGtkEmoteLabel *self;

	self = LATTICE_GTK_EMOTE_LABEL(widget);
	*minimum = *natural = 0;
	if (self->label != NULL)
		gtk_widget_measure(self->label, orientation, for_size, minimum, natural, minimum_baseline,
		                   natural_baseline);
}

static void
lattice_gtk_emote_label_size_allocate(
	GtkWidget *widget,
	int        width,
	int        height,
	int        baseline
){
	LatticeGtkEmoteLabel *self;
	PangoLayout *layout;
	gint ox;
	gint oy;
	guint i;

	self = LATTICE_GTK_EMOTE_LABEL(widget);
	if (self->label == NULL)
		return;
	gtk_widget_allocate(self->label, width, height, baseline, NULL);
	layout = gtk_label_get_layout(GTK_LABEL(self->label));
	gtk_label_get_layout_offsets(GTK_LABEL(self->label), &ox, &oy);
	for (i = 0; i < self->pictures->len && i < self->indices->len; i++)
	{
		PangoRectangle rect;
		GskTransform *where;
		gint x;
		gint y;

		pango_layout_index_to_pos(layout, g_array_index(self->indices, gint, i), &rect);
		x = ox + PANGO_PIXELS(rect.x);
		y = oy + PANGO_PIXELS(rect.y) + MAX(0, (PANGO_PIXELS(rect.height) - self->size) / 2);
		where = gsk_transform_translate(NULL, &GRAPHENE_POINT_INIT((float)x, (float)y));
		gtk_widget_allocate(g_ptr_array_index(self->pictures, i), self->size, self->size, -1, where);
	}
}

static void
lattice_gtk_emote_label_class_init(
	LatticeGtkEmoteLabelClass *klass
){
	GtkWidgetClass *widget_class;

	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_emote_label_dispose;
	widget_class = GTK_WIDGET_CLASS(klass);
	widget_class->get_request_mode = lattice_gtk_emote_label_get_request_mode;
	widget_class->measure = lattice_gtk_emote_label_measure;
	widget_class->size_allocate = lattice_gtk_emote_label_size_allocate;
}

static void
lattice_gtk_emote_label_init(
	LatticeGtkEmoteLabel *self
){
	self->pictures = g_ptr_array_new();
	self->indices = g_array_new(FALSE, FALSE, sizeof(gint));
}

/*
 * lattice_gtk_emote_text:
 *
 * The body of a message with custom emoji: the object markup in a
 * wrapping, selectable label, a square reserved for each emoji, the
 * images (fetched through the authenticated media path at that size)
 * laid over them.  Falls back to the plain label if the markup does not
 * parse (checked as every body label is, links allowed:
 * lattice_gtk_markup_parses()) or does not match the emoji runs.
 */
GtkWidget *
lattice_gtk_emote_text(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeRichText *rich;
	LatticeGtkEmoteLabel *self;
	PangoAttrList *attrs;
	GListModel *spans;
	const gchar *markup;
	const gchar *text;
	const gchar *p;
	guint n;
	guint i;
	guint k;

	rich = lattice_timeline_item_get_rich_text(item);
	markup = (rich != NULL) ? lattice_rich_text_get_object_markup(rich) : NULL;
	if (!lattice_gtk_markup_parses(markup))
		return lattice_gtk_markup_label(lattice_timeline_item_get_markup(item), lattice_timeline_item_get_body(item));

	self = g_object_new(LATTICE_TYPE_GTK_EMOTE_LABEL, NULL);
	self->size = lattice_gtk_zoom_px(chat->backend, EMOTE_INLINE_SIZE);
	self->label = lattice_gtk_markup_label(markup, NULL);
	gtk_widget_set_parent(self->label, GTK_WIDGET(self));
	gtk_widget_set_halign(GTK_WIDGET(self), GTK_ALIGN_START);

	/* a square per U+FFFC; the images go there, in order */
	attrs = pango_attr_list_new();
	text = gtk_label_get_text(GTK_LABEL(self->label));
	for (p = strstr(text, LATTICE_RICH_TEXT_OBJECT); p != NULL; p = strstr(p + 3, LATTICE_RICH_TEXT_OBJECT))
	{
		PangoRectangle box = { 0, -self->size * PANGO_SCALE * 4 / 5, self->size * PANGO_SCALE,
		                       self->size * PANGO_SCALE };
		PangoAttribute *shape;
		gint index;

		index = (gint)(p - text);
		shape = pango_attr_shape_new(&box, &box);
		shape->start_index = (guint)index;
		shape->end_index = (guint)index + 3;
		pango_attr_list_insert(attrs, shape);
		g_array_append_val(self->indices, index);
	}
	gtk_label_set_attributes(GTK_LABEL(self->label), attrs);
	pango_attr_list_unref(attrs);

	spans = lattice_rich_text_get_spans(rich);
	n = g_list_model_get_n_items(spans);
	k = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(spans, i);
		g_autofree gchar *code = NULL;
		GtkWidget *picture;

		if ((lattice_text_span_get_style(span) & LATTICE_TEXT_STYLE_EMOTE) == 0)
			continue;
		if (k >= self->indices->len)
			break;
		code = g_strndup(lattice_rich_text_get_text(rich) + lattice_text_span_get_start(span),
		                 lattice_text_span_get_end(span) - lattice_text_span_get_start(span));
		picture = gtk_picture_new();
		gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_CONTAIN);
		lattice_gtk_emote_set_preview(chat->backend, picture, lattice_text_span_get_link(span), NULL, code);
		gtk_accessible_update_property(GTK_ACCESSIBLE(picture), GTK_ACCESSIBLE_PROPERTY_LABEL, code, -1);
		gtk_widget_set_parent(picture, GTK_WIDGET(self));
		g_ptr_array_add(self->pictures, picture);
		lattice_gtk_media_load_picture(chat->backend, picture, lattice_text_span_get_link(span),
		                               (guint)self->size, (guint)self->size);
		k++;
	}
	return GTK_WIDGET(self);
}

/* ── the check of make gui-smoke ─────────────────────────────────────── */

/* The first widget under @widget (itself included) that is an emoji label
 * or, with @chip, a reaction of a custom emoji. */
static GtkWidget *
smoke_find(
	GtkWidget *widget,
	gboolean   chip
){
	GtkWidget *child;

	if (chip ? gtk_widget_has_css_class(widget, "lattice-reaction") && GTK_IS_BOX(gtk_button_get_child(GTK_BUTTON(widget)))
	         : LATTICE_IS_GTK_EMOTE_LABEL(widget))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = smoke_find(child, chip);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/*
 * lattice_gtk_emote_smoke_report:
 *
 * How large the custom emoji of the open room are: in a message, in a
 * reaction, and in what hovering over that reaction shows.
 */
void
lattice_gtk_emote_smoke_report(
	LatticeGtkBackend *self
){
	GtkWidget *label = smoke_find(self->chat->scroller, FALSE);
	GtkWidget *chip = smoke_find(self->chat->scroller, TRUE);
	gint inline_size = 0;
	gint chip_size = 0;
	gint hover_size = 0;

	if (label != NULL && LATTICE_GTK_EMOTE_LABEL(label)->pictures->len > 0)
		inline_size = gtk_widget_get_height(g_ptr_array_index(LATTICE_GTK_EMOTE_LABEL(label)->pictures, 0));
	if (chip != NULL)
	{
		g_autoptr(GtkTooltip) tooltip = g_object_new(GTK_TYPE_TOOLTIP, NULL);
		Preview *preview = g_object_get_data(G_OBJECT(chip), "lattice-emoji-preview");
		gboolean shown = FALSE;

		/* measured, not its height: the row may not be on screen */
		gtk_widget_measure(gtk_widget_get_first_child(gtk_button_get_child(GTK_BUTTON(chip))), GTK_ORIENTATION_VERTICAL, -1,
		                   NULL, &chip_size, NULL, NULL);
		g_signal_emit_by_name(chip, "query-tooltip", 0, 0, FALSE, tooltip, &shown);
		if (shown && preview != NULL && preview->shown != NULL)
			gtk_widget_measure(gtk_widget_get_first_child(preview->shown), GTK_ORIENTATION_VERTICAL, -1, NULL,
			                   &hover_size, NULL, NULL);
	}
	g_print("gui-smoke: a custom emoji is %d px in a message, %d px in a reaction, %d px on hovering\n", inline_size,
	        chip_size, hover_size);
	if (chip != NULL)
	{
		Preview *preview = g_object_get_data(G_OBJECT(chip), "lattice-emoji-preview");

		g_print("gui-smoke: hovering says: %s\n", preview != NULL && preview->said != NULL ? preview->said : "nothing");
	}
}

/* ── pack actions in the sticker picker ──────────────────────────────── */

/* The backend, not the pane: a pane may close (and its chat be freed)
 * before the homeserver answers. */
typedef struct
{
	LatticeGtkBackend *backend;  /* ref */
	gchar             *what;
	gboolean           publish;  /* which call this completes */
} ActionData;

static void
action_data_free(
	ActionData *a
){
	g_object_unref(a->backend);
	g_free(a->what);
	g_free(a);
}

static void
on_emotes_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ActionData *a;
	g_autoptr(GError) error = NULL;

	a = user_data;
	if (a->publish ? lattice_account_publish_sticker_pack_finish(LATTICE_ACCOUNT(source), result, &error)
	               : lattice_account_set_emote_room_enabled_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(a->backend, a->what);
	else
		lattice_gtk_toast(a->backend, error->message);
	action_data_free(a);
}

static ActionData *
action_new(
	LatticeGtkBackend *backend,
	const gchar       *what,
	gboolean           publish
){
	ActionData *a;

	a = g_new0(ActionData, 1);
	a->backend = g_object_ref(backend);
	a->what = g_strdup(what);
	a->publish = publish;
	return a;
}

static void
on_publish_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	LatticeAccount *account;
	LatticeStickerPack *pack;
	const gchar *room;
	GtkWidget *picker;

	chat = user_data;
	account = lattice_app_get_active_account(chat->backend->app);
	pack = g_object_get_data(G_OBJECT(button), "lattice-pack");
	room = g_object_get_data(G_OBJECT(button), "lattice-room");
	picker = gtk_widget_get_ancestor(GTK_WIDGET(button), ADW_TYPE_DIALOG);
	if (picker != NULL)
		adw_dialog_close(ADW_DIALOG(picker));
	if (account == NULL || pack == NULL)
		return;
	lattice_account_publish_sticker_pack_async(account, pack, room, lattice_sticker_pack_get_id(pack), NULL,
	                                           on_emotes_done,
	                                           action_new(chat->backend, room != NULL ? "Pack published in this room"
	                                                                         : "Pack published to your account", TRUE));
}

static void
on_delete_pack_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *backend = user_data;
	LatticeAccount *account = g_object_get_data(G_OBJECT(dialog), "lattice-account");
	LatticeStickerPack *pack = g_object_get_data(G_OBJECT(dialog), "lattice-pack");

	/* the account that was asked, whichever is shown by now */
	if (g_strcmp0(response, "delete") != 0 || pack == NULL || account == NULL || backend->app == NULL ||
	    !lattice_account_get_signed_in(account))
		return;
	lattice_account_delete_room_pack_async(account, lattice_sticker_pack_get_room_id(pack),
	                                       lattice_sticker_pack_get_state_key(pack), NULL, on_emotes_done,
	                                       action_new(backend, "Pack deleted from the room", TRUE));
}

/* Deleting a room's pack removes it for everyone there: ask first. */
static void
on_delete_pack_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	LatticeStickerPack *pack = g_object_get_data(G_OBJECT(button), "lattice-pack");
	GtkWidget *picker = gtk_widget_get_ancestor(GTK_WIDGET(button), ADW_TYPE_DIALOG);
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);
	AdwDialog *dialog;

	if (pack == NULL || account == NULL)
		return;
	if (picker != NULL)
		adw_dialog_close(ADW_DIALOG(picker));
	dialog = adw_alert_dialog_new("Delete this pack?", "Its stickers and emoji disappear for everyone in the room.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "delete", "Delete", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "delete", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-pack", g_object_ref(pack), g_object_unref);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-account", g_object_ref(account), g_object_unref);
	/* the dialog may outlive the pane: it answers to the backend */
	g_signal_connect(dialog, "response", G_CALLBACK(on_delete_pack_response), chat->backend);
	adw_dialog_present(dialog, chat->backend->window);
}

static void
on_everywhere_toggled(
	GtkToggleButton *button,
	gpointer         user_data
){
	LatticeGtkChat *chat;
	LatticeAccount *account;
	LatticeStickerPack *pack;
	gboolean on;

	chat = user_data;
	account = lattice_app_get_active_account(chat->backend->app);
	pack = g_object_get_data(G_OBJECT(button), "lattice-pack");
	if (account == NULL || pack == NULL)
		return;
	on = gtk_toggle_button_get_active(button);
	lattice_account_set_emote_room_enabled_async(account, lattice_sticker_pack_get_room_id(pack),
	                                             lattice_sticker_pack_get_state_key(pack), on, NULL, on_emotes_done,
	                                             action_new(chat->backend, on ? "Pack offered in every room"
	                                                                 : "Pack offered in its room only", FALSE));
}

static GtkWidget *
small_button(
	const gchar *label,
	const gchar *tooltip
){
	GtkWidget *button;

	button = gtk_button_new_with_label(label);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "caption");
	gtk_widget_set_tooltip_text(button, tooltip);
	return button;
}

/*
 * lattice_gtk_emote_pack_header:
 *
 * The title of one pack in the picker, with what may be done with it:
 * a local pack can be published (to the account, or to the open room
 * when the library says the user may), a room pack can be offered in
 * every room.  The demo and signed-out states show the title only.
 */
GtkWidget *
lattice_gtk_emote_pack_header(
	LatticeGtkChat     *chat,
	LatticeStickerPack *pack
){
	LatticeAccount *account;
	GtkWidget *box;
	GtkWidget *title;
	GtkWidget *button;

	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	title = gtk_label_new(lattice_sticker_pack_get_display_name(pack));
	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(title, TRUE);
	gtk_widget_add_css_class(title, "heading");
	gtk_box_append(GTK_BOX(box), title);
	account = lattice_app_get_active_account(chat->backend->app);
	if (account == NULL)
		return box;

	switch (lattice_sticker_pack_get_source(pack))
	{
	case LATTICE_STICKER_PACK_SOURCE_LOCAL:
		button = small_button("Publish", "Publish this pack to your account (usable on every device)");
		g_object_set_data_full(G_OBJECT(button), "lattice-pack", g_object_ref(pack), g_object_unref);
		g_signal_connect(button, "clicked", G_CALLBACK(on_publish_clicked), chat);
		gtk_box_append(GTK_BOX(box), button);
		if (chat->room_id != NULL && lattice_account_can_publish_room_pack(account, chat->room_id))
		{
			button = small_button("To room", "Publish this pack in this room, for everyone here");
			g_object_set_data_full(G_OBJECT(button), "lattice-pack", g_object_ref(pack), g_object_unref);
			g_object_set_data_full(G_OBJECT(button), "lattice-room", g_strdup(chat->room_id), g_free);
			g_signal_connect(button, "clicked", G_CALLBACK(on_publish_clicked), chat);
			gtk_box_append(GTK_BOX(box), button);
		}
		break;
	case LATTICE_STICKER_PACK_SOURCE_ROOM:
		if (lattice_account_can_publish_room_pack(account, lattice_sticker_pack_get_room_id(pack)))
		{
			button = small_button("Delete", "Delete this pack from its room, for everyone there");
			gtk_widget_add_css_class(button, "error");
			g_object_set_data_full(G_OBJECT(button), "lattice-pack", g_object_ref(pack), g_object_unref);
			g_signal_connect(button, "clicked", G_CALLBACK(on_delete_pack_clicked), chat);
			gtk_box_append(GTK_BOX(box), button);
		}
		button = gtk_toggle_button_new_with_label("Everywhere");
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "caption");
		gtk_widget_set_tooltip_text(button, "Offer this room's pack in every room");
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button),
		                             lattice_account_get_emote_room_enabled(account,
		                                                                    lattice_sticker_pack_get_room_id(pack),
		                                                                    lattice_sticker_pack_get_state_key(pack)));
		g_object_set_data_full(G_OBJECT(button), "lattice-pack", g_object_ref(pack), g_object_unref);
		g_signal_connect(button, "toggled", G_CALLBACK(on_everywhere_toggled), chat);
		gtk_box_append(GTK_BOX(box), button);
		break;
	case LATTICE_STICKER_PACK_SOURCE_USER:
	default:
		break;
	}
	return box;
}

/* ── /sticker ────────────────────────────────────────────────────────── */

/*
 * lattice_gtk_emote_sticker_command:
 *
 * `/sticker NAME` sends the best match of the room's sticker packs
 * (local and from the server; the library searches); `/sticker` alone
 * opens the picker.
 */
void
lattice_gtk_emote_sticker_command(
	LatticeGtkChat *chat,
	const gchar    *argument
){
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(GListModel) found = NULL;
	g_autoptr(LatticeSticker) sticker = NULL;
	g_autofree gchar *name = NULL;

	name = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	if (*name == '\0')
	{
		lattice_gtk_stickers_open(chat);
		return;
	}
	packs = lattice_app_get_sticker_packs(chat->backend->app, chat->room_id, LATTICE_STICKER_USAGE_STICKER);
	found = lattice_sticker_packs_search(packs, name, LATTICE_STICKER_USAGE_STICKER, 1);
	if (g_list_model_get_n_items(found) == 0)
	{
		g_autofree gchar *text = !lattice_sticker_store_is_loaded(lattice_app_get_stickers(chat->backend->app))
		                         ? g_strdup("Sticker packs are still loading; try again in a moment")
		                         : g_strdup_printf("No sticker called \xe2\x80\x9c%s\xe2\x80\x9d", name);

		lattice_gtk_toast(chat->backend, text);
		return;
	}
	sticker = g_list_model_get_item(found, 0);
	lattice_gtk_stickers_send(chat, sticker);
}
