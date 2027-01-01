/* lattice-gtk-timeline.c - one transcript row per LatticeTimelineItem
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The transcript is a GtkListView over LatticeTimelineModel, so only the
 * rows on screen exist and a 100 000-event room scrolls like a short one.
 * This factory builds a row's widgets on bind from the item alone: the
 * model has already decided runs, dividers, the unread marker, edits,
 * reactions, reply previews and send states, and the item's Pango markup
 * comes from the allowlist sanitizer or the Markdown renderer.
 *
 * The cozy layout follows clawtilla's transcript:
 *
 *   others, run start   [avatar] Name  12:04  (badges)
 *                                body
 *   others, continued   12:05    body          (time overlaid in the gutter)
 *   own                                 12:06
 *                                [ bubble ]    (right-aligned, accent)
 *
 * and ui.compact draws IRC-like lines: time, name on run starts, body,
 * no bubbles, no avatars.  The model's items-changed is exact, so a
 * reaction or an edit rebinds just that row.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* ── small builders ──────────────────────────────────────────────────── */

/**
 * lattice_gtk_markup_parses:
 * @markup: library markup
 *
 * The markup came from liblattice, balanced and escaped by construction;
 * this is the belt to that braces.  GtkLabel handles <a href> itself and
 * pango_parse_markup() does not know it, so the link tags are taken out
 * (lattice_gtk_markup_strip_links()) before asking Pango.  Every label
 * given library markup checks it this way, the custom-emoji body too.
 *
 * Returns: whether a #GtkLabel can show @markup
 */
gboolean
lattice_gtk_markup_parses(
	const gchar *markup
){
	g_autofree gchar *plain = NULL;

	if (markup == NULL)
		return FALSE;
	plain = lattice_gtk_markup_strip_links(markup);
	return plain != NULL && pango_parse_markup(plain, -1, 0, NULL, NULL, NULL, NULL);
}

/*
 * lattice_gtk_markup_label:
 *
 * A wrapping, selectable body label from library markup, or from the plain
 * text should the markup ever fail to parse (a label that cannot parse
 * shows nothing at all).
 */
/* ui.tab_width, as the transcript draws with it (read_options() sets it). */
static gint tab_columns = 4;

/**
 * lattice_gtk_timeline_set_tab_width:
 * @columns: ui.tab_width (1..16)
 *
 * How many columns of the code font a tab advances in message text.
 */
void
lattice_gtk_timeline_set_tab_width(
	gint columns
){
	tab_columns = CLAMP(columns, 1, 16);
}

/*
 * apply_tabs:
 *
 * Tab stops every tab_columns columns of the code font, measured in
 * @label's own Pango context (so the zoom and the display's resolution
 * count).  Pango's default is 8 spaces; code blocks read better at 4.
 * The text keeps its tab characters (copying gives them back).  Two
 * stops: Pango repeats the last interval after them.
 */
static void
apply_tabs(
	GtkWidget *label
){
	g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(label, NULL);
	const gchar *mono = lattice_render_style_get_monospace(lattice_render_style_get_default());
	PangoFontDescription *desc = pango_font_description_from_string(mono != NULL ? mono : "monospace");
	g_autofree gchar *spaces = g_strnfill((gsize)tab_columns, ' ');
	PangoTabArray *tabs;
	gint width = 0;

	if (pango_font_description_get_family(desc) == NULL)
		pango_font_description_set_family(desc, "monospace");
	pango_layout_set_font_description(layout, desc);
	pango_font_description_free(desc);
	pango_layout_set_text(layout, spaces, -1);
	pango_layout_get_pixel_size(layout, &width, NULL);
	if (width <= 0)
		return;
	tabs = pango_tab_array_new_with_positions(2, TRUE, PANGO_TAB_LEFT, width, PANGO_TAB_LEFT, width * 2);
	gtk_label_set_tabs(GTK_LABEL(label), tabs);
	pango_tab_array_free(tabs);
}

GtkWidget *
lattice_gtk_markup_label(
	const gchar *markup,
	const gchar *plain
){
	GtkWidget *label;

	label = gtk_label_new(NULL);
	if (lattice_gtk_markup_parses(markup))
		gtk_label_set_markup(GTK_LABEL(label), markup);
	else
		gtk_label_set_text(GTK_LABEL(label), plain != NULL ? plain : "");
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	/* a label that does not fill its place is made as narrow as its number
	 * of lines allows: a text a little too long for one line became two
	 * short ones.  Its natural width is the unwrapped text's instead. */
	gtk_label_set_natural_wrap_mode(GTK_LABEL(label), GTK_NATURAL_WRAP_NONE);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	gtk_widget_add_css_class(label, "lattice-body");
	apply_tabs(label);
	return label;
}

/*
 * rich_blocks:
 *
 * A message with a quote, or with code drawn apart from its text
 * (ui.code_style), as lattice_rich_text_get_n_blocks() splits it: one
 * label per block, a quote's label inside one .lattice-quote box per
 * level (the left border is its bar), so the bar runs down every line
 * the label wraps onto ("▎ " in one label marked only the first), a code
 * block in its own box, as wide as the message column.
 */
static GtkWidget *
rich_blocks(
	LatticeRichText *rich,
	gboolean         notice
){
	GtkWidget *box;
	guint n;
	guint i;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_set_halign(box, GTK_ALIGN_START);
	gtk_widget_add_css_class(box, "lattice-blocks");
	n = lattice_rich_text_get_n_blocks(rich);
	for (i = 0; i < n; i++)
	{
		const gchar *markup = lattice_rich_text_get_block_markup(rich, i);
		gboolean code = lattice_rich_text_get_block_is_code(rich, i);
		GtkWidget *block;
		guint depth;
		guint d;

		if (code)
		{
			block = lattice_gtk_code_block(markup, lattice_rich_text_get_block_language(rich, i));
			gtk_widget_set_halign(box, GTK_ALIGN_FILL);
		}
		else if (lattice_rich_text_get_block_inline_code(rich, i) != NULL)
			block = lattice_gtk_code_text(markup, lattice_rich_text_get_block_inline_code(rich, i));
		else
			block = lattice_gtk_markup_label(markup, "");
		if (notice)
			gtk_widget_add_css_class(block, "lattice-notice");
		depth = lattice_rich_text_get_block_quote_depth(rich, i);
		for (d = 0; d < depth; d++)
		{
			GtkWidget *quote = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

			gtk_widget_add_css_class(quote, "lattice-quote");
			gtk_widget_set_halign(quote, code ? GTK_ALIGN_FILL : GTK_ALIGN_START);
			gtk_box_append(GTK_BOX(quote), block);
			block = quote;
		}
		gtk_box_append(GTK_BOX(box), block);
	}
	return box;
}

/**
 * lattice_gtk_rich_text_new:
 * @rich: sanitized text
 *
 * @rich drawn as a message's is, outside of a transcript.
 *
 * Returns: (transfer floating): a label, or a box of blocks
 */
GtkWidget *
lattice_gtk_rich_text_new(
	LatticeRichText *rich
){
	if (lattice_rich_text_get_n_blocks(rich) > 0)
		return rich_blocks(rich, FALSE);
	return lattice_gtk_markup_label(lattice_rich_text_get_markup(rich), lattice_rich_text_get_text(rich));
}

/* Every message label under @widget at most @chars wide, and as wide as
 * its bubble, which would otherwise keep an empty side (an own bubble). */
static void
body_max_width(
	GtkWidget *widget,
	gint       chars
){
	GtkWidget *child;

	if (GTK_IS_LABEL(widget))
	{
		gtk_label_set_max_width_chars(GTK_LABEL(widget), chars);
		gtk_label_set_natural_wrap_mode(GTK_LABEL(widget), GTK_NATURAL_WRAP_INHERIT);
		gtk_widget_set_halign(widget, GTK_ALIGN_FILL);
		return;
	}
	if (gtk_widget_has_css_class(widget, "lattice-blocks") || gtk_widget_has_css_class(widget, "lattice-quote") ||
	    gtk_widget_has_css_class(widget, "lattice-code-text"))
		gtk_widget_set_halign(widget, GTK_ALIGN_FILL);
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		body_max_width(child, chars);
}

static GtkWidget *
caption(
	const gchar *text,
	const gchar *css_class
){
	GtkWidget *label;

	label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	if (css_class != NULL)
		gtk_widget_add_css_class(label, css_class);
	return label;
}

/*
 * blurhash_texture:
 *
 * The BlurHash placeholder at a small size (it is a blur; the GPU scales
 * it), keeping the media's aspect ratio.
 */
static GdkTexture *
blurhash_texture(
	const gchar *hash,
	guint        media_w,
	guint        media_h
){
	g_autoptr(GBytes) pixels = NULL;
	guint w;
	guint h;

	w = 32;
	h = (media_w > 0 && media_h > 0) ? MAX(1u, MIN(64u, 32u * media_h / media_w)) : 24;
	pixels = lattice_blurhash_decode(hash, w, h, 1.0, NULL);
	if (pixels == NULL)
		return NULL;
	return gdk_memory_texture_new((gint)w, (gint)h, GDK_MEMORY_R8G8B8A8, pixels, (gsize)w * 4);
}

/* The size a media placeholder is drawn at, within the caps, keeping aspect. */
static void
media_size(
	guint  media_w,
	guint  media_h,
	gint   max_w,
	gint   max_h,
	gint  *w,
	gint  *h
){
	gdouble scale;

	if (media_w == 0 || media_h == 0)
	{
		*w = max_w;
		*h = max_h * 2 / 3;
		return;
	}
	scale = MIN((gdouble)max_w / media_w, (gdouble)max_h / media_h);
	scale = MIN(scale, 1.0);
	*w = MAX(48, (gint)(media_w * scale));
	*h = MAX(48, (gint)(media_h * scale));
}

/* The picture itself replaced its stand-in: the label over it, which would
 * cover a part of it for good, goes. */
static void
on_media_shown(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	gtk_widget_set_visible(GTK_WIDGET(user_data),
	                       gtk_picture_get_paintable(GTK_PICTURE(object)) == NULL);
}

/*
 * on_media_paintable:
 *
 * The real image arrived in a media block's picture: the frame takes its
 * shape.  The frame was sized from the event's info.w / info.h, which a
 * sender may leave out or get wrong (some bridges and clients do), and
 * the picture covers its frame, so a wrong shape cut the image off.  The
 * texture is the image scaled down (keeping its aspect), never up, so it
 * is grown back to at least the size the event claimed before the caps
 * apply.
 */
static void
on_media_paintable(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	GdkPaintable *paintable;
	LatticeGtkSizeBin *bin;
	gint tex_w;
	gint tex_h;
	gint max_w;
	gint max_h;
	guint media_w;
	guint media_h;
	gdouble grow;
	gint w;
	gint h;

	(void)pspec;
	bin = LATTICE_GTK_SIZE_BIN(user_data);
	paintable = gtk_picture_get_paintable(GTK_PICTURE(object));
	if (paintable == NULL)
		return;
	tex_w = gdk_paintable_get_intrinsic_width(paintable);
	tex_h = gdk_paintable_get_intrinsic_height(paintable);
	if (tex_w <= 0 || tex_h <= 0)
		return;

	/* the caps and the event's claimed size, stored with the block */
	max_w = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(bin), "lattice-media-max-w"));
	max_h = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(bin), "lattice-media-max-h"));
	media_w = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(bin), "lattice-media-w"));
	media_h = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(bin), "lattice-media-h"));

	/* the texture is no bigger than the original: grow it back to the
	 * size the event gave, so a small thumbnail of a big image is not
	 * drawn small */
	grow = 1.0;
	if (media_w > 0 && media_h > 0)
		grow = MAX(1.0, MAX((gdouble)media_w / tex_w, (gdouble)media_h / tex_h));
	media_size((guint)(tex_w * grow + 0.5), (guint)(tex_h * grow + 0.5), max_w, max_h, &w, &h);
	lattice_gtk_size_bin_set_shape(bin, MIN(w, LATTICE_GTK_MEDIA_MIN_W), w, (gdouble)h / MAX(w, 1));
}

/* ── row parts ───────────────────────────────────────────────────────── */

static GtkWidget *
divider(
	const gchar *text,
	const gchar *css_class
){
	GtkWidget *row;
	GtkWidget *left;
	GtkWidget *right;
	GtkWidget *label;

	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(row, css_class);
	left = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
	right = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_widget_set_valign(left, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(right, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(left, TRUE);
	gtk_widget_set_hexpand(right, TRUE);
	label = gtk_label_new(text);
	gtk_box_append(GTK_BOX(row), left);
	gtk_box_append(GTK_BOX(row), label);
	gtk_box_append(GTK_BOX(row), right);
	gtk_widget_set_margin_start(row, LATTICE_GTK_ROW_MARGIN);
	gtk_widget_set_margin_end(row, LATTICE_GTK_ROW_MARGIN);
	return row;
}

/* "Name: first line" from the model, split so the name can be styled. */
static GtkWidget *
reply_quote(
	LatticeTimelineItem *item
){
	const gchar *preview;
	const gchar *colon;
	GtkWidget *box;
	GtkWidget *who;
	GtkWidget *text;
	g_autofree gchar *name = NULL;

	preview = lattice_timeline_item_get_reply_preview(item);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(box, "lattice-reply-quote");
	gtk_widget_set_halign(box, GTK_ALIGN_START);
	gtk_widget_set_margin_bottom(box, 4);
	if (preview == NULL)
	{
		gtk_box_append(GTK_BOX(box), caption("In reply to an earlier message", NULL));
		return box;
	}
	colon = strstr(preview, ": ");
	if (colon != NULL)
	{
		name = g_strndup(preview, (gsize)(colon - preview));
		who = caption(name, "lattice-reply-sender");
		gtk_box_append(GTK_BOX(box), who);
		preview = colon + 2;
	}
	text = caption(preview, NULL);
	gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(text), 60);
	gtk_label_set_single_line_mode(GTK_LABEL(text), TRUE);
	gtk_box_append(GTK_BOX(box), text);
	return box;
}

/* The picture or video of @gesture's frame, opened. */
static void
media_open(
	GtkGestureClick *gesture,
	LatticeGtkChat  *chat
){
	LatticeTimelineItem *item;
	GtkWidget *frame;

	item = g_object_get_data(G_OBJECT(gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture))),
	                         "lattice-item");
	if (item == NULL)
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	frame = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	/* ui.gif_autoplay click: a click on a playing image stops it */
	if (GTK_IS_OVERLAY(frame) && gtk_overlay_get_child(GTK_OVERLAY(frame)) != NULL &&
	    lattice_gtk_animation_watch_stop(gtk_overlay_get_child(GTK_OVERLAY(frame))))
		return;
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
		lattice_gtk_media_play(chat->backend, item);
	else
		lattice_gtk_media_view(chat->backend, chat->room_id, item);
}

static void
on_media_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	/* a finger may be about to scroll: on_media_released() */
	if (lattice_gtk_gesture_is_touch(GTK_GESTURE(gesture)))
		lattice_gtk_gesture_landed(GTK_GESTURE(gesture), x, y);
	else
		media_open(gesture, user_data);
}

static void
on_media_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	if (lattice_gtk_gesture_is_tap(GTK_GESTURE(gesture), x, y))
		media_open(gesture, user_data);
}

/*
 * caption_label:
 *
 * The caption of an image, video, audio or file (spec v1.10): the
 * sender's text as a message, formatted when they formatted it,
 * wrapped under the media.  NULL when the item has none.
 */
static GtkWidget *
caption_label(
	LatticeTimelineItem *item
){
	LatticeRichText *rich;
	GtkWidget *label;

	if (lattice_timeline_item_get_caption(item) == NULL)
		return NULL;
	rich = lattice_timeline_item_get_rich_text(item);
	if (rich != NULL && lattice_rich_text_get_n_blocks(rich) > 0)
		label = rich_blocks(rich, FALSE);
	else
		label = lattice_gtk_markup_label(lattice_timeline_item_get_markup(item),
		                                 lattice_timeline_item_get_caption(item));
	gtk_widget_add_css_class(label, "lattice-media-caption");
	gtk_widget_set_halign(label, GTK_ALIGN_START);
	return label;
}

static GtkWidget *media_block(LatticeGtkChat *chat, LatticeTimelineItem *item, gboolean sticker);

/* "Show": the real block takes the stand-in's place. */
static void
on_hidden_media_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	GtkWidget *stand_in = g_object_get_data(G_OBJECT(button), "lattice-stand-in");
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(button), "lattice-item");
	GtkWidget *parent = gtk_widget_get_parent(stand_in);
	GtkWidget *block;

	lattice_app_show_media(chat->backend->app, chat->room_id, item);
	if (!GTK_IS_BOX(parent))
		return;
	block = media_block(chat, item, lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_STICKER);
	gtk_box_insert_child_after(GTK_BOX(parent), block, stand_in);
	gtk_box_remove(GTK_BOX(parent), stand_in);
}

/* What stands for a picture of a room whose media is hidden
 * (media.hidden_rooms): what it is and "Show"; nothing of it is drawn or
 * downloaded.  Its caption is text and stays. */
static GtkWidget *
hidden_media_block(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             sticker
){
	gboolean video = lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO;
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *button = gtk_button_new_with_label("Show");
	GtkWidget *label = gtk_label_new(sticker ? "Hidden sticker" : video ? "Hidden video" : "Hidden picture");
	GtkWidget *text;

	gtk_widget_add_css_class(card, "lattice-file-card");
	gtk_widget_add_css_class(card, "lattice-media-hidden");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(card), gtk_image_new_from_icon_name("view-conceal-symbolic"));
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(card), label);
	g_object_set_data(G_OBJECT(button), "lattice-stand-in", box);
	g_object_set_data_full(G_OBJECT(button), "lattice-item", g_object_ref(item), g_object_unref);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", G_CALLBACK(on_hidden_media_clicked), chat);
	gtk_box_append(GTK_BOX(card), button);
	gtk_box_append(GTK_BOX(box), card);
	text = sticker ? NULL : caption_label(item);
	if (text != NULL)
		gtk_box_append(GTK_BOX(box), text);
	return box;
}

/* What a screen reader says for a picture, a video or a sticker. */
static gchar *
media_name(
	LatticeTimelineItem *item,
	gboolean             sticker
){
	const gchar *text = sticker ? lattice_timeline_item_get_body(item) : lattice_timeline_item_get_media_filename(item);
	const gchar *what = sticker ? "Sticker"
	                    : lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO ? "Play video"
	                                                                                               : "Open picture";

	return text != NULL && text[0] != '\0' ? g_strdup_printf("%s, %s", what, text) : g_strdup(what);
}

/*
 * media_block:
 *
 * An image, video or sticker: the BlurHash (or a flat card) at once, the
 * real thumbnail in its place when it arrives (within
 * media.auto_download_max_mb), an icon and size badge, a caption.  A
 * click opens the viewer (or plays a video).
 */
static GtkWidget *
media_block(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             sticker
){
	GtkGesture *click;
	GtkWidget *box;
	GtkWidget *frame;
	GtkWidget *picture;
	GtkWidget *size_label;
	GtkWidget *badge;
	GtkWidget *label;
	GtkWidget *bin;
	g_autoptr(GdkTexture) texture = NULL;
	g_autofree gchar *size = NULL;
	g_autofree gchar *tooltip = NULL;
	g_autofree gchar *spoken = NULL;
	GdkPaintable *stand_in;
	const gchar *filename;
	const gchar *hash;
	gint max_w;
	gint max_h;
	gint w;
	gint h;

	if (!lattice_app_get_media_shown(chat->backend->app, chat->room_id, item))
		return hidden_media_block(chat, item, sticker);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	max_w = sticker ? 160 : LATTICE_GTK_MEDIA_MAX_W;
	max_h = sticker ? 160 : LATTICE_GTK_MEDIA_MAX_H;
	media_size(lattice_timeline_item_get_media_width(item), lattice_timeline_item_get_media_height(item),
	           max_w, max_h, &w, &h);

	/* a click opens it: a button for a screen reader, with a name */
	frame = g_object_new(GTK_TYPE_OVERLAY, "accessible-role", GTK_ACCESSIBLE_ROLE_BUTTON, NULL);
	gtk_widget_add_css_class(frame, "lattice-media");
	gtk_widget_set_overflow(frame, GTK_OVERFLOW_HIDDEN);
	/* w x h when there is room, narrower (the same shape) when the pane
	 * is: never a minimum the panes beside it must make room for.  The
	 * shape is the event's until the real image says otherwise
	 * (on_media_paintable). */
	bin = lattice_gtk_size_bin_new(frame, MIN(w, LATTICE_GTK_MEDIA_MIN_W), w, (gdouble)h / MAX(w, 1));
	gtk_widget_set_halign(bin, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(box), bin);
	g_object_set_data(G_OBJECT(bin), "lattice-media-max-w", GINT_TO_POINTER(max_w));
	g_object_set_data(G_OBJECT(bin), "lattice-media-max-h", GINT_TO_POINTER(max_h));
	g_object_set_data(G_OBJECT(bin), "lattice-media-w", GUINT_TO_POINTER(lattice_timeline_item_get_media_width(item)));
	g_object_set_data(G_OBJECT(bin), "lattice-media-h",
	                  GUINT_TO_POINTER(lattice_timeline_item_get_media_height(item)));

	hash = lattice_timeline_item_get_media_blurhash(item);
	if (hash != NULL)
		texture = blurhash_texture(hash, lattice_timeline_item_get_media_width(item),
		                           lattice_timeline_item_get_media_height(item));
	stand_in = texture != NULL ? GDK_PAINTABLE(texture) : NULL;
	picture = gtk_picture_new_for_paintable(stand_in);
	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
	gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);
	gtk_overlay_set_child(GTK_OVERLAY(frame), picture);
	/* connected after the BlurHash went in: the next paintable is the
	 * real image (a cached one arrives inside load_picture) */
	g_signal_connect_object(picture, "notify::paintable", G_CALLBACK(on_media_paintable), bin, G_CONNECT_DEFAULT);
	/* in the badge below: the size, or why the picture cannot be shown */
	size_label = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(size_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(size_label), 0.0f);
	/* the real image, through the library's authenticated (and decrypted)
	 * media path; a GIF, WebP or APNG image plays as ui.gif_autoplay says
	 * (its frames from the original: a server thumbnail is a still) */
	if (lattice_timeline_item_get_media_mxc(item) != NULL &&
	    lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_VIDEO &&
	    lattice_gtk_media_auto_ok(chat->backend, lattice_timeline_item_get_media_size(item)))
	{
		LatticeGifAutoplay mode = lattice_gtk_media_gif_autoplay(chat->backend);

		if ((sticker || lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE) &&
		    lattice_media_is_animatable_mime(lattice_timeline_item_get_media_mimetype(item)) &&
		    lattice_gtk_media_can_animate(chat->backend, chat->room_id) && mode != LATTICE_GIF_AUTOPLAY_NEVER)
			lattice_gtk_media_load_animated(chat->backend, picture, lattice_timeline_item_get_media_mxc(item),
			                                (guint)w, (guint)h, mode, frame,
			                                lattice_timeline_item_get_media_filename(item));
		else
			lattice_gtk_media_load_message_picture(chat->backend, picture, item, (guint)w, (guint)h,
			                                       GTK_LABEL(size_label));
	}
	g_object_set_data_full(G_OBJECT(frame), "lattice-item", g_object_ref(item), g_object_unref);
	click = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_PRIMARY);
	g_signal_connect(click, "pressed", G_CALLBACK(on_media_pressed), chat);
	g_signal_connect(click, "released", G_CALLBACK(on_media_released), chat);
	gtk_widget_add_controller(frame, GTK_EVENT_CONTROLLER(click));
	gtk_widget_set_cursor_from_name(frame, "pointer");
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_VIDEO)
	{
		GtkWidget *play = gtk_image_new_from_icon_name("media-playback-start-symbolic");

		gtk_image_set_pixel_size(GTK_IMAGE(play), 48);
		gtk_widget_set_halign(play, GTK_ALIGN_CENTER);
		gtk_widget_set_valign(play, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(play, "lattice-media-badge");
		gtk_overlay_add_overlay(GTK_OVERLAY(frame), play);
	}

	/* what is coming and how big it is, until the picture is there to see */
	badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_add_css_class(badge, "lattice-media-badge");
	gtk_box_append(GTK_BOX(badge), gtk_image_new_from_icon_name(sticker ? "face-smile-symbolic"
	                                                                     : "image-x-generic-symbolic"));
	if (!sticker && lattice_timeline_item_get_media_size(item) > 0)
		size = lattice_text_format_size(lattice_timeline_item_get_media_size(item));
	if (size != NULL)
		gtk_label_set_text(GTK_LABEL(size_label), size);
	gtk_box_append(GTK_BOX(badge), size_label);
	gtk_widget_set_visible(size_label, *gtk_label_get_text(GTK_LABEL(size_label)) != '\0');
	gtk_widget_set_halign(badge, GTK_ALIGN_START);
	gtk_widget_set_valign(badge, GTK_ALIGN_END);
	gtk_widget_set_margin_start(badge, 8);
	gtk_widget_set_margin_bottom(badge, 8);
	gtk_overlay_add_overlay(GTK_OVERLAY(frame), badge);
	if (gtk_picture_get_paintable(GTK_PICTURE(picture)) != stand_in)
		gtk_widget_set_visible(badge, FALSE); /* cached: it is there already */
	else
		g_signal_connect_object(picture, "notify::paintable", G_CALLBACK(on_media_shown), badge, G_CONNECT_DEFAULT);

	/* the caption when there is one (the name is then the tooltip), else
	 * the file name, dim */
	label = sticker ? NULL : caption_label(item);
	if (label != NULL)
		gtk_box_append(GTK_BOX(box), label);
	else if (!sticker && lattice_timeline_item_get_media_filename(item) != NULL)
	{
		GtkWidget *name = caption(lattice_timeline_item_get_media_filename(item), "lattice-meta");

		gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
		gtk_label_set_max_width_chars(GTK_LABEL(name), 40);
		gtk_box_append(GTK_BOX(box), name);
	}
	/* the size is in the tooltip too: its label goes with the stand-in */
	filename = lattice_timeline_item_get_media_filename(item);
	if (filename != NULL && size != NULL)
		tooltip = g_strdup_printf("%s (%s)", filename, size);
	if (sticker)
		gtk_widget_set_tooltip_text(frame, lattice_timeline_item_get_body(item));
	else
		gtk_widget_set_tooltip_text(frame, tooltip != NULL ? tooltip : filename != NULL ? filename : size);
	spoken = media_name(item, sticker);
	gtk_accessible_update_property(GTK_ACCESSIBLE(frame), GTK_ACCESSIBLE_PROPERTY_LABEL, spoken, -1);
	return box;
}

static void
on_download_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	lattice_gtk_media_save_clicked(chat->backend, GTK_WIDGET(button));
}

static void
on_play_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	LatticeTimelineItem *item;

	chat = user_data;
	item = g_object_get_data(G_OBJECT(button), "lattice-item");
	if (item != NULL)
		lattice_gtk_media_play(chat->backend, item);
}

static void
show_preview(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	lattice_gtk_file_preview_show(chat->backend, lattice_timeline_item_get_media_mxc(item),
	                              lattice_timeline_item_get_media_filename(item),
	                              lattice_timeline_item_get_media_mimetype(item));
}

static void
on_preview_clicked(
	GtkButton *button,
	gpointer   user_data
){
	show_preview(user_data, g_object_get_data(G_OBJECT(button), "lattice-item"));
}

/* A click on the card beside its buttons. */
static void
on_card_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));

	if (n_press == 1 && gtk_widget_contains(widget, x, y))
		show_preview(user_data, g_object_get_data(G_OBJECT(widget), "lattice-item"));
}

/* A click on @part of a card shows the file, too. */
static void
preview_on_click(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *part
){
	GtkGesture *click = gtk_gesture_click_new();

	g_object_set_data_full(G_OBJECT(part), "lattice-item", g_object_ref(item), g_object_unref);
	g_signal_connect(click, "released", G_CALLBACK(on_card_released), chat);
	gtk_widget_add_controller(part, GTK_EVENT_CONTROLLER(click));
	gtk_widget_set_cursor_from_name(part, "pointer");
}

/* A file: icon from its type, name, size, a download button, and a preview
 * of text. */
static GtkWidget *
file_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *card;
	GtkWidget *text;
	GtkWidget *name;
	GtkWidget *button;
	GtkWidget *icon;
	g_autoptr(GIcon) gicon = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *size = NULL;
	const gchar *mime;

	card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(card, "lattice-file-card");
	gtk_widget_set_halign(card, GTK_ALIGN_START);

	mime = lattice_timeline_item_get_media_mimetype(item);
	if (mime != NULL)
		type = g_content_type_from_mime_type(mime);
	gicon = (type != NULL) ? g_content_type_get_symbolic_icon(type) : NULL;
	/* a type without an icon in the theme would show as a missing image */
	if (gicon != NULL && !gtk_icon_theme_has_gicon(gtk_icon_theme_get_for_display(gdk_display_get_default()), gicon))
		g_clear_object(&gicon);
	icon = (gicon != NULL) ? gtk_image_new_from_gicon(gicon) : gtk_image_new_from_icon_name("text-x-generic-symbolic");
	gtk_image_set_pixel_size(GTK_IMAGE(icon), 32);
	gtk_box_append(GTK_BOX(card), icon);

	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	name = caption(lattice_timeline_item_get_media_filename(item) != NULL
	               ? lattice_timeline_item_get_media_filename(item) : "file", "lattice-file-name");
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(name), 36);
	gtk_box_append(GTK_BOX(text), name);
	size = lattice_text_format_size(lattice_timeline_item_get_media_size(item));
	gtk_box_append(GTK_BOX(text), caption(size, "lattice-meta"));
	gtk_box_append(GTK_BOX(card), text);

	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_FILE &&
	    lattice_timeline_item_get_media_mxc(item) != NULL &&
	    lattice_file_preview_is_supported(lattice_timeline_item_get_media_filename(item), mime,
	                                      lattice_timeline_item_get_media_size(item)))
	{
		preview_on_click(chat, item, icon);
		preview_on_click(chat, item, text);
		button = gtk_button_new_from_icon_name("view-reveal-symbolic");
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "circular");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(button, "Preview");
		g_object_set_data_full(G_OBJECT(button), "lattice-item", g_object_ref(item), g_object_unref);
		g_signal_connect(button, "clicked", G_CALLBACK(on_preview_clicked), chat);
		gtk_box_append(GTK_BOX(card), button);
	}
	button = gtk_button_new_from_icon_name("folder-download-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "circular");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, "Save as\xe2\x80\xa6");
	g_object_set_data_full(G_OBJECT(button), "lattice-item", g_object_ref(item), g_object_unref);
	g_signal_connect(button, "clicked", G_CALLBACK(on_download_clicked), chat);
	gtk_box_append(GTK_BOX(card), button);
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO)
	{
		button = gtk_button_new_from_icon_name("media-playback-start-symbolic");
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "circular");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_set_tooltip_text(button, "Play");
		g_object_set_data_full(G_OBJECT(button), "lattice-item", g_object_ref(item), g_object_unref);
		g_signal_connect(button, "clicked", G_CALLBACK(on_play_clicked), chat);
		gtk_box_append(GTK_BOX(card), button);
	}
	/* a caption goes under the card */
	{
		GtkWidget *label = caption_label(item);
		GtkWidget *box;

		if (label == NULL)
			return card;
		box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		gtk_box_append(GTK_BOX(box), card);
		gtk_box_append(GTK_BOX(box), label);
		return box;
	}
}

/* The body of a text-like row: emote, notice, big emoji, deleted, undecryptable. */
static GtkWidget *
text_block(
	LatticeTimelineItem *item
){
	LatticeTimelineItemKind kind;
	LatticeRichText *rich;
	GtkWidget *label;

	kind = lattice_timeline_item_get_kind(item);
	switch (kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_EMOTE:
	{
		g_autofree gchar *name = g_markup_escape_text(lattice_timeline_item_get_sender_name(item), -1);
		g_autofree gchar *markup = g_strdup_printf("* %s %s", name, lattice_timeline_item_get_markup(item));
		g_autofree gchar *plain = g_strdup_printf("* %s %s", lattice_timeline_item_get_sender_name(item),
		                                          lattice_timeline_item_get_body(item));

		label = lattice_gtk_markup_label(markup, plain);
		gtk_widget_add_css_class(label, "lattice-emote");
		return label;
	}
	case LATTICE_TIMELINE_ITEM_KIND_REDACTED:
		label = caption("Message deleted", "lattice-deleted");
		return label;
	case LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE:
	{
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		const gchar *detail = lattice_timeline_item_get_verification_detail(item);
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);

		gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name("dialog-password-symbolic"));
		label = caption("Unable to decrypt this message", NULL);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_box_append(GTK_BOX(line), label);
		gtk_widget_add_css_class(line, "lattice-undecryptable");
		gtk_box_append(GTK_BOX(box), line);
		if (detail != NULL)
		{
			label = caption(detail, "lattice-meta");
			gtk_label_set_wrap(GTK_LABEL(label), TRUE);
			gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
			gtk_box_append(GTK_BOX(box), label);
		}
		return box;
	}
	default:
		break;
	}
	/* a quote or code in it: blocks, each drawn on its own */
	rich = lattice_timeline_item_get_rich_text(item);
	if (rich != NULL && lattice_rich_text_get_n_blocks(rich) > 0)
		return rich_blocks(rich, kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE);
	label = lattice_gtk_markup_label(lattice_timeline_item_get_markup(item), lattice_timeline_item_get_body(item));
	if (kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE)
		gtk_widget_add_css_class(label, "lattice-notice");
	if (lattice_timeline_item_get_big_emoji(item))
		gtk_widget_add_css_class(label, "lattice-big-emoji");
	return label;
}

/*
 * url_preview_card:
 *
 * A link preview under a message (security.url_previews; the library
 * never fetches one in an encrypted room): the site, the title and the
 * description as plain text (never markup), the image from mxc:// at
 * thumbnail size through the authenticated media path.
 */
static GtkWidget *
url_preview_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	LatticeUrlPreview   *preview
){
	GtkWidget *card;
	GtkWidget *text;
	GtkWidget *label;

	card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	gtk_widget_add_css_class(card, "lattice-file-card");
	gtk_widget_add_css_class(card, "lattice-url-preview");
	gtk_widget_set_halign(card, GTK_ALIGN_START);
	gtk_widget_set_margin_top(card, 6);
	if (lattice_url_preview_get_image_mxc(preview) != NULL &&
	    lattice_app_get_media_shown(chat->backend->app, chat->room_id, item))
	{
		GtkWidget *picture = gtk_picture_new();
		GtkWidget *square;

		gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_COVER);
		gtk_widget_add_css_class(picture, "lattice-url-preview-image");
		/* a picture asks for its own width when its height is fixed, and
		 * took the room from the text; small beside it on a phone */
		square = lattice_gtk_size_bin_new(picture, 40, chat->narrow ? 40 : 72, 1.0);
		gtk_widget_set_valign(square, GTK_ALIGN_START);
		gtk_box_append(GTK_BOX(card), square);
		lattice_gtk_media_load_picture(chat->backend, picture, lattice_url_preview_get_image_mxc(preview), 72, 72);
	}
	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	label = gtk_label_new(lattice_url_preview_get_site_name(preview) != NULL
	                      ? lattice_url_preview_get_site_name(preview) : lattice_url_preview_get_url(preview));
	gtk_widget_add_css_class(label, "lattice-meta");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
	gtk_box_append(GTK_BOX(text), label);
	if (lattice_url_preview_get_title(preview) != NULL)
	{
		label = gtk_label_new(lattice_url_preview_get_title(preview));
		gtk_widget_add_css_class(label, "heading");
		gtk_label_set_xalign(GTK_LABEL(label), 0.0);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_lines(GTK_LABEL(label), 2);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
		gtk_box_append(GTK_BOX(text), label);
	}
	if (lattice_url_preview_get_description(preview) != NULL)
	{
		label = gtk_label_new(lattice_url_preview_get_description(preview));
		gtk_label_set_xalign(GTK_LABEL(label), 0.0);
		gtk_label_set_wrap(GTK_LABEL(label), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_lines(GTK_LABEL(label), 3);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
		gtk_box_append(GTK_BOX(text), label);
	}
	gtk_box_append(GTK_BOX(card), text);
	return card;
}

static GtkWidget *content_block_inner(LatticeGtkChat *chat, LatticeTimelineItem *item);

/* What the message is, with its link preview under it when it has one. */
static GtkWidget *
content_block(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *inner;
	GtkWidget *box;
	GtkWidget *video = NULL;
	LatticeUrlPreview *preview;
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

	inner = content_block_inner(chat, item);
	preview = lattice_timeline_item_get_url_preview(item);
	/* a link to a video: its player (lattice-gtk-video.c), not a preview */
	if (kind == LATTICE_TIMELINE_ITEM_KIND_TEXT || kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE)
		video = lattice_gtk_video_card(chat, item, lattice_timeline_item_get_encrypted(item));
	if (preview == NULL && video == NULL)
		return inner;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(box), inner);
	if (video != NULL)
		gtk_box_append(GTK_BOX(box), video);
	else
		gtk_box_append(GTK_BOX(box), url_preview_card(chat, item, preview));
	return box;
}

/* What the message is: text, media, a file. */
static GtkWidget *
content_block_inner(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		{
			/* a video file plays in its card, as a linked video does
			 * (lattice-gtk-video.c); its caption goes under it */
			GtkWidget *card = lattice_gtk_video_upload_card(chat, item);
			GtkWidget *box;
			GtkWidget *label;

			if (card == NULL)
				return media_block(chat, item, FALSE);
			box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
			gtk_box_append(GTK_BOX(box), card);
			label = caption_label(item);
			if (label != NULL)
				gtk_box_append(GTK_BOX(box), label);
			return box;
		}
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		return media_block(chat, item, FALSE);
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
		return media_block(chat, item, TRUE);
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		if (lattice_timeline_item_get_is_voice(item))
			return lattice_gtk_voice_card(chat, item);
		{
			/* an audio file plays in the chat (lattice-gtk-audio.c) */
			GtkWidget *player = lattice_gtk_audio_card(chat, item);

			return player != NULL ? player : file_card(chat, item);
		}
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		return file_card(chat, item);
	case LATTICE_TIMELINE_ITEM_KIND_POLL:
		return lattice_gtk_poll_card(chat, item);
	case LATTICE_TIMELINE_ITEM_KIND_GAME:
		return lattice_gtk_game_card(chat, item);
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		return lattice_gtk_location_card(chat, item);
	case LATTICE_TIMELINE_ITEM_KIND_TEXT:
	case LATTICE_TIMELINE_ITEM_KIND_NOTICE:
		/* custom emoji are drawn as images, in a text view of their own */
		if (lattice_gtk_emote_present(item))
		{
			GtkWidget *view = lattice_gtk_emote_text(chat, item);

			if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_NOTICE)
				gtk_widget_add_css_class(view, "lattice-notice");
			return view;
		}
		return text_block(item);
	default:
		return text_block(item);
	}
}

static gboolean
is_media(
	LatticeTimelineItem *item
){
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		return TRUE;
	default:
		return lattice_timeline_item_get_big_emoji(item);
	}
}

/* ── reactions, state, receipts ──────────────────────────────────────── */

static void
on_reaction_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;

	chat = user_data;
	if (chat->controller == NULL)
		return;
	if (!lattice_chat_controller_toggle_reaction(chat->controller,
	                                             g_object_get_data(G_OBJECT(button), "lattice-event"),
	                                             g_object_get_data(G_OBJECT(button), "lattice-key"), &error))
		lattice_gtk_toast(chat->backend, error->message);
}

static void
on_add_reaction_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	lattice_gtk_chat_react_picker(chat, g_object_get_data(G_OBJECT(button), "lattice-event"), GTK_WIDGET(button),
	                              gtk_widget_get_width(GTK_WIDGET(button)) / 2.0,
	                              gtk_widget_get_height(GTK_WIDGET(button)) / 2.0);
}

/* a custom emoji's picture in a chip at 100 % zoom, as high as an emoji there */
#define REACTION_IMAGE_SIZE (18)

/* One chip per key, the own ones highlighted; a click toggles the own one. */
static GtkWidget *
reactions_bar(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             own
){
	GListModel *reactions;
	GtkWidget *bar;
	GtkWidget *add;
	guint i;

	reactions = lattice_timeline_item_get_reactions(item);
	if (g_list_model_get_n_items(reactions) == 0)
		return NULL;
	/* on a phone three of them can be wider than the message */
	bar = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(bar), 4);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(bar), 4);
	gtk_widget_set_halign(bar, own ? GTK_ALIGN_END : GTK_ALIGN_START);
	gtk_widget_set_margin_top(bar, 4);
	for (i = 0; i < g_list_model_get_n_items(reactions); i++)
	{
		g_autoptr(LatticeReaction) r = g_list_model_get_item(reactions, i);
		g_autofree gchar *name = chat->controller != NULL
			? lattice_chat_controller_name_reaction(chat->controller, r)
			: g_strdup(lattice_reaction_get_key(r));
		g_autofree gchar *text = g_strdup_printf("%s %u", name, lattice_reaction_get_count(r));
		GtkWidget *chip;

		if (lattice_reaction_get_image(r) != NULL)
		{
			/* a custom emoji: its picture beside the count */
			g_autofree gchar *count = g_strdup_printf("%u", lattice_reaction_get_count(r));
			GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 5);

			gtk_box_append(GTK_BOX(box), lattice_gtk_stickers_thumbnail(chat->backend, lattice_reaction_get_image(r),
			                               lattice_gtk_zoom_px(chat->backend, REACTION_IMAGE_SIZE)));
			gtk_box_append(GTK_BOX(box), gtk_label_new(count));
			chip = gtk_button_new();
			gtk_button_set_child(GTK_BUTTON(chip), box);
			gtk_accessible_update_property(GTK_ACCESSIBLE(chip), GTK_ACCESSIBLE_PROPERTY_LABEL, text, -1);
		}
		else
			chip = gtk_button_new_with_label(text);
		/* larger, and who reacted, on hovering */
		lattice_gtk_emote_set_reaction_preview(chat, chip, r);
		gtk_widget_add_css_class(chip, "lattice-reaction");
		gtk_widget_add_css_class(chip, "flat");
		if (lattice_reaction_get_mine(r))
			gtk_widget_add_css_class(chip, "mine");
		g_object_set_data_full(G_OBJECT(chip), "lattice-event",
		                       g_strdup(lattice_timeline_item_get_event_id(item)), g_free);
		g_object_set_data_full(G_OBJECT(chip), "lattice-key", g_strdup(lattice_reaction_get_key(r)), g_free);
		g_signal_connect(chip, "clicked", G_CALLBACK(on_reaction_clicked), chat);
		adw_wrap_box_append(ADW_WRAP_BOX(bar), chip);
	}
	add = gtk_button_new_from_icon_name("face-smile-symbolic");
	gtk_widget_add_css_class(add, "lattice-reaction");
	gtk_widget_add_css_class(add, "flat");
	gtk_widget_set_tooltip_text(add, "Add a reaction");
	g_object_set_data_full(G_OBJECT(add), "lattice-event", g_strdup(lattice_timeline_item_get_event_id(item)), g_free);
	g_signal_connect(add, "clicked", G_CALLBACK(on_add_reaction_clicked), chat);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), add);
	return bar;
}

/* The summary under a thread root opens the thread beside the room. */
static void
on_thread_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	if (chat->room_id != NULL)
		lattice_gtk_threads_open(chat->backend, chat->room_id, g_object_get_data(G_OBJECT(button), "lattice-root"));
}

/*
 * thread_bar:
 *
 * "3 replies · Bob: sounds good" under a message that starts a thread
 * (lattice_thread_describe(), plain text), with the thread's unread
 * count; not drawn inside the thread view itself.
 */
static GtkWidget *
thread_bar(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             own
){
	LatticeThread *thread;
	GtkWidget *button;
	GtkWidget *box;
	GtkWidget *label;
	g_autofree gchar *text = NULL;

	thread = lattice_timeline_item_get_thread(item);
	if (thread == NULL || chat->thread_root != NULL || lattice_thread_get_reply_count(thread) == 0)
		return NULL;
	text = lattice_thread_describe(thread);
	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name("mail-reply-all-symbolic"));
	label = gtk_label_new(text);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
	gtk_box_append(GTK_BOX(box), label);
	if (lattice_thread_get_unread_count(thread) > 0)
	{
		g_autofree gchar *n = g_strdup_printf("%u", lattice_thread_get_unread_count(thread));
		GtkWidget *badge = gtk_label_new(n);

		gtk_widget_add_css_class(badge, "lattice-unread-badge");
		if (lattice_thread_get_highlight_count(thread) > 0)
			gtk_widget_add_css_class(badge, "highlight");
		gtk_box_append(GTK_BOX(box), badge);
	}
	button = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(button), box);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "lattice-thread-summary");
	gtk_widget_set_halign(button, own ? GTK_ALIGN_END : GTK_ALIGN_START);
	gtk_widget_set_margin_top(button, 2);
	gtk_widget_set_tooltip_text(button, "Open the thread");
	g_object_set_data_full(G_OBJECT(button), "lattice-root", g_strdup(lattice_thread_get_root_id(thread)), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_thread_clicked), chat);
	return button;
}

typedef struct
{
	LatticeGtkTarget *target;
	gchar            *txn_id;
} Retry;

static void
retry_free(
	gpointer data
){
	Retry *r = data;

	lattice_gtk_target_free(r->target);
	g_free(r->txn_id);
	g_free(r);
}

static void
retry_run(
	gpointer data
){
	Retry *r = data;
	g_autoptr(GError) error = NULL;
	Retry *again;

	if (lattice_chat_controller_retry(r->target->controller, r->txn_id, &error))
		return;
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		lattice_gtk_target_toast(r->target, error->message);
		return;
	}
	again = g_new0(Retry, 1);
	again->target = lattice_gtk_target_copy(r->target);
	again->txn_id = g_strdup(r->txn_id);
	lattice_gtk_unverified_ask(r->target, error->message, retry_run, again, retry_free);
}

/*
 * lattice_gtk_retry_message:
 *
 * Sends the failed message @txn_id of @chat's conversation again, asking
 * about unverified sessions first.
 */
void
lattice_gtk_retry_message(
	LatticeGtkChat *chat,
	const gchar    *txn_id
){
	Retry *r;

	if (chat->controller == NULL)
		return;
	r = g_new0(Retry, 1);
	r->target = lattice_gtk_target_new(chat);
	r->txn_id = g_strdup(txn_id);
	retry_run(r);
	retry_free(r);
}

static void
on_retry_clicked(
	GtkButton *button,
	gpointer   user_data
){
	lattice_gtk_retry_message(user_data, g_object_get_data(G_OBJECT(button), "lattice-txn"));
}

static void
on_discard_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GError) error = NULL;

	chat = user_data;
	if (chat->controller != NULL &&
	    !lattice_chat_controller_discard(chat->controller, g_object_get_data(G_OBJECT(button), "lattice-txn"), &error))
		lattice_gtk_toast(chat->backend, error->message);
}

/*
 * meta_line:
 *
 * The small line under a message: "(edited)", an unverified-device
 * warning, "Sending…", "Not sent" with Retry, who has read it.  NULL when
 * there is nothing to say.
 */
static GtkWidget *
meta_line(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             own
){
	GtkWidget *line;
	gboolean any;
	LatticeVerification trust;

	/* a narrow window puts the buttons on a second line */
	line = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(line), 6);
	adw_wrap_box_set_align(ADW_WRAP_BOX(line), own ? 1.0f : 0.0f);
	gtk_widget_set_halign(line, own ? GTK_ALIGN_END : GTK_ALIGN_START);
	gtk_widget_set_margin_top(line, 2);
	any = FALSE;

	if (lattice_timeline_item_get_edited(item))
	{
		adw_wrap_box_append(ADW_WRAP_BOX(line), caption("(edited)", "lattice-meta"));
		any = TRUE;
	}

	trust = lattice_timeline_item_get_verification(item);
	if (lattice_timeline_item_get_encrypted(item) &&
	    (trust == LATTICE_VERIFICATION_UNVERIFIED || trust == LATTICE_VERIFICATION_UNKNOWN_DEVICE ||
	     trust == LATTICE_VERIFICATION_UNTRUSTED_FORWARDED))
	{
		GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
		const gchar *text;

		text = (trust == LATTICE_VERIFICATION_UNVERIFIED) ? "Unverified session"
		       : (trust == LATTICE_VERIFICATION_UNKNOWN_DEVICE) ? "Unknown session" : "Sender not confirmed";
		gtk_widget_add_css_class(badge, "lattice-unverified-badge");
		gtk_box_append(GTK_BOX(badge), gtk_image_new_from_icon_name(trust == LATTICE_VERIFICATION_UNTRUSTED_FORWARDED
		                                                            ? "dialog-information-symbolic"
		                                                            : "dialog-warning-symbolic"));
		gtk_box_append(GTK_BOX(badge), gtk_label_new(text));
		gtk_widget_set_tooltip_text(badge, lattice_verification_describe(trust));
		adw_wrap_box_append(ADW_WRAP_BOX(line), badge);
		any = TRUE;
	}

	/* clear text in an encrypted room: anybody on the way could have written it */
	if (lattice_timeline_item_get_cleartext_warning(item))
	{
		GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

		gtk_widget_add_css_class(badge, "lattice-unverified-badge");
		gtk_box_append(GTK_BOX(badge), gtk_image_new_from_icon_name("channel-insecure-symbolic"));
		gtk_box_append(GTK_BOX(badge), gtk_label_new("Not encrypted"));
		gtk_widget_set_tooltip_text(badge, lattice_timeline_item_get_verification_detail(item));
		adw_wrap_box_append(ADW_WRAP_BOX(line), badge);
		any = TRUE;
	}

	switch (lattice_timeline_item_get_send_state(item))
	{
	case LATTICE_SEND_STATE_SENDING:
		adw_wrap_box_append(ADW_WRAP_BOX(line), caption("Sending\xe2\x80\xa6", "lattice-meta"));
		any = TRUE;
		break;
	case LATTICE_SEND_STATE_FAILED:
	{
		LatticeHeldState held = lattice_timeline_item_get_held(item);
		GtkWidget *retry = gtk_button_new_with_label(held != LATTICE_HELD_STATE_NONE ? "Send" : "Retry");
		GtkWidget *discard = gtk_button_new_with_label("Discard");
		GtkWidget *why;
		const gchar *reason = lattice_timeline_item_get_send_error(item);

		/* an earlier run's: it waits for the user, who may have to know that
		 * it can already be there */
		if (held == LATTICE_HELD_STATE_MAYBE_SENT)
			reason = "May have been sent already, before lattice closed";
		else if (held == LATTICE_HELD_STATE_UNSENT)
			reason = "Not sent before lattice closed";
		/* the library's reason (plain text, no secrets); long ones ellipsize */
		adw_wrap_box_append(ADW_WRAP_BOX(line), gtk_image_new_from_icon_name("dialog-error-symbolic"));
		why = caption(reason != NULL ? reason : "Not sent", "lattice-failed");
		gtk_label_set_ellipsize(GTK_LABEL(why), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(why), 60);
		gtk_widget_set_tooltip_text(why, reason != NULL ? reason : "Not sent");
		adw_wrap_box_append(ADW_WRAP_BOX(line), why);
		gtk_widget_add_css_class(retry, "flat");
		gtk_widget_add_css_class(retry, "small");
		g_object_set_data_full(G_OBJECT(retry), "lattice-txn", g_strdup(lattice_timeline_item_get_txn_id(item)),
		                       g_free);
		g_signal_connect(retry, "clicked", G_CALLBACK(on_retry_clicked), chat);
		adw_wrap_box_append(ADW_WRAP_BOX(line), retry);
		gtk_widget_add_css_class(discard, "flat");
		gtk_widget_add_css_class(discard, "small");
		g_object_set_data_full(G_OBJECT(discard), "lattice-txn", g_strdup(lattice_timeline_item_get_txn_id(item)),
		                       g_free);
		g_signal_connect(discard, "clicked", G_CALLBACK(on_discard_clicked), chat);
		adw_wrap_box_append(ADW_WRAP_BOX(line), discard);
		gtk_widget_add_css_class(line, "lattice-failed");
		any = TRUE;
		break;
	}
	case LATTICE_SEND_STATE_SENT:
	default:
		break;
	}

	if (!any)
	{
		g_object_ref_sink(line);
		g_object_unref(line);
		return NULL;
	}
	return line;
}

/* The message's time, in ui.time_format. */
static gchar *
time_text(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	return lattice_text_time_label(lattice_timeline_item_get_timestamp(item), chat->time_format);
}

/* A small green shield after the time of a verified message's header. */
static void
append_verified(
	GtkWidget           *header,
	LatticeTimelineItem *item
){
	GtkWidget *icon;

	if (!lattice_timeline_item_get_encrypted(item) ||
	    lattice_timeline_item_get_verification(item) != LATTICE_VERIFICATION_VERIFIED)
		return;
	icon = gtk_image_new_from_icon_name("channel-secure-symbolic");
	gtk_image_set_pixel_size(GTK_IMAGE(icon), 12);
	gtk_widget_add_css_class(icon, "lattice-verified-badge");
	gtk_widget_set_tooltip_text(icon, lattice_verification_describe(LATTICE_VERIFICATION_VERIFIED));
	gtk_box_append(GTK_BOX(header), icon);
}

static GtkWidget *
sender_label(
	LatticeTimelineItem *item
){
	GtkWidget *who;
	g_autofree gchar *hue = NULL;

	who = gtk_label_new(lattice_timeline_item_get_sender_name(item));
	gtk_label_set_ellipsize(GTK_LABEL(who), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign(GTK_LABEL(who), 0.0f);
	gtk_widget_add_css_class(who, "lattice-sender");
	hue = g_strdup_printf("hue-%u", lattice_text_sender_hue(lattice_timeline_item_get_sender_id(item)));
	gtk_widget_add_css_class(who, hue);
	gtk_widget_set_tooltip_text(who, lattice_timeline_item_get_sender_id(item));
	return who;
}

/* ── context menu ────────────────────────────────────────────────────── */

static void
on_row_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkChat *chat;
	GtkWidget *row;
	LatticeTimelineItem *item;

	(void)n_press;
	chat = user_data;
	row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	item = g_object_get_data(G_OBJECT(row), "lattice-item");
	if (item == NULL || lattice_timeline_item_is_virtual(item))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	lattice_gtk_chat_show_menu(chat, item, row, x, y);
}

/* Held with a finger: what a small thing in the message says (a reaction,
 * who read it), else the menu, with what a finger cannot do in the message
 * itself.  Claimed, so letting go neither presses a button nor opens a
 * picture. */
static gboolean
on_row_held(
	GtkWidget *row,
	gdouble    x,
	gdouble    y,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");

	if (item == NULL || lattice_timeline_item_is_virtual(item))
		return FALSE;
	if (!lattice_gtk_touch_tip_at(row, x, y))
		lattice_gtk_chat_show_touch_menu(chat, item, row, x, y);
	return TRUE;
}

/* the pointer on a row: its message is highlighted, the toolbar over it
 * (a finger holds the message instead, and would tap the toolbar unseen) */
static void
on_row_enter(
	GtkEventControllerMotion *motion,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	(void)x;
	(void)y;
	if (lattice_gtk_is_touch())
		return;
	lattice_gtk_chat_hover_row(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(motion)));
}

static void
on_row_leave(
	GtkEventControllerMotion *motion,
	gpointer                  user_data
){
	lattice_gtk_chat_leave_row(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(motion)));
}

/* ── layouts ─────────────────────────────────────────────────────────── */

/*
 * fit_margins:
 *
 * What stays free at both sides of @row, which shows @item: nothing beside
 * a divider (it has its own), and the gutter before an own message.
 */
static void
fit_margins(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);
	gint margin = lattice_gtk_timeline_margin(chat);
	gint start = margin;

	if (kind == LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER || kind == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER)
		start = margin = 0;
	else if (g_object_get_data(G_OBJECT(row), "lattice-own") != NULL)
		start += lattice_gtk_zoom_px(chat->backend, LATTICE_GTK_GUTTER);
	gtk_widget_set_margin_start(row, start);
	gtk_widget_set_margin_end(row, margin);
}

/*
 * build_own:
 *
 * The own user's message: right-aligned, a time over the first bubble of
 * a run, the bubble (or bare media), then state and reactions.
 */
static void
build_own(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	GtkWidget *content;
	GtkWidget *extra;
	gboolean run_start;

	run_start = lattice_timeline_item_get_run_start(item);
	g_object_set_data(G_OBJECT(row), "lattice-own", GINT_TO_POINTER(TRUE));
	fit_margins(chat, item, row);

	if (run_start)
	{
		g_autofree gchar *at = time_text(chat, item);
		GtkWidget *label = caption(at, "lattice-time");

		gtk_widget_set_halign(label, GTK_ALIGN_END);
		gtk_widget_set_margin_bottom(label, 2);
		gtk_box_append(GTK_BOX(row), label);
	}

	if (is_media(item))
	{
		content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		if (lattice_timeline_item_get_reply_to(item) != NULL)
			gtk_box_append(GTK_BOX(content), reply_quote(item));
		gtk_box_append(GTK_BOX(content), content_block(chat, item));
		gtk_widget_set_halign(content, GTK_ALIGN_END);
	}
	else
	{
		GtkWidget *body;

		content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		gtk_widget_add_css_class(content, "lattice-bubble");
		gtk_widget_add_css_class(content, "own");
		if (!run_start)
			gtk_widget_add_css_class(content, "cont");
		if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED)
			gtk_widget_add_css_class(content, "failed");
		else if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENDING)
			gtk_widget_add_css_class(content, "sending");
		if (lattice_timeline_item_get_reply_to(item) != NULL)
			gtk_box_append(GTK_BOX(content), reply_quote(item));
		body = content_block(chat, item);
		if (GTK_IS_LABEL(body) || gtk_widget_has_css_class(body, "lattice-blocks"))
			body_max_width(body, 56);
		gtk_box_append(GTK_BOX(content), body);
		gtk_widget_set_halign(content, GTK_ALIGN_END);
	}
	gtk_box_append(GTK_BOX(row), content);

	extra = meta_line(chat, item, TRUE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(row), extra);
	extra = reactions_bar(chat, item, TRUE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(row), extra);
	extra = thread_bar(chat, item, TRUE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(row), extra);
}

/*
 * build_other:
 *
 * Someone else's message: the avatar and a header on a run's first
 * message, the body indented past the avatar, and on continuations the
 * time overlaid in the gutter (an overlay costs no width, so the body
 * column never moves).
 */
static void
build_other(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	GtkWidget *line;
	GtkWidget *gutter;
	GtkWidget *column;
	GtkWidget *extra;
	gboolean run_start;

	run_start = lattice_timeline_item_get_run_start(item);
	line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

	gutter = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_size_request(gutter, lattice_gtk_zoom_px(chat->backend, LATTICE_GTK_GUTTER), -1);
	if (run_start && chat->show_avatars)
	{
		GtkWidget *avatar = adw_avatar_new(lattice_gtk_zoom_px(chat->backend, LATTICE_GTK_AVATAR),
		                                   lattice_timeline_item_get_sender_name(item), TRUE);

		lattice_gtk_media_load_avatar(chat->backend, avatar, lattice_timeline_item_get_avatar_mxc(item));
		/* a click opens the picture in the viewer */
		lattice_gtk_avatar_make_viewable(chat->backend, avatar, lattice_timeline_item_get_avatar_mxc(item),
		                                 lattice_timeline_item_get_sender_name(item));
		gtk_widget_set_valign(avatar, GTK_ALIGN_START);
		gtk_widget_set_margin_top(avatar, 2);
		gtk_box_append(GTK_BOX(gutter), avatar);
	}
	if (!run_start)
	{
		g_autofree gchar *at = time_text(chat, item);
		GtkWidget *slot = gtk_overlay_new();
		GtkWidget *label = caption(at, "lattice-time");

		gtk_overlay_set_child(GTK_OVERLAY(slot), gutter);
		gtk_widget_set_halign(label, GTK_ALIGN_END);
		gtk_widget_set_valign(label, GTK_ALIGN_START);
		gtk_widget_set_margin_end(label, 10);
		gtk_widget_set_margin_top(label, 2);
		gtk_widget_add_css_class(label, "lattice-gutter-time");
		gtk_overlay_add_overlay(GTK_OVERLAY(slot), label);
		gutter = slot;
	}
	gtk_box_append(GTK_BOX(line), gutter);

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(column, TRUE);
	if (run_start)
	{
		GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		g_autofree gchar *at = time_text(chat, item);

		gtk_box_append(GTK_BOX(header), sender_label(item));
		gtk_box_append(GTK_BOX(header), caption(at, "lattice-time"));
		append_verified(header, item);
		gtk_widget_set_margin_bottom(header, 2);
		gtk_box_append(GTK_BOX(column), header);
	}
	if (lattice_timeline_item_get_reply_to(item) != NULL)
		gtk_box_append(GTK_BOX(column), reply_quote(item));
	gtk_box_append(GTK_BOX(column), content_block(chat, item));
	extra = meta_line(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	extra = reactions_bar(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	extra = thread_bar(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	gtk_box_append(GTK_BOX(line), column);
	gtk_box_append(GTK_BOX(row), line);
}

/*
 * build_compact:
 *
 * ui.compact: one column of times, the name on a run's first line, the
 * body; no bubbles, no avatars, own messages drawn like everyone's.
 */
static void
build_compact(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	GtkWidget *line;
	GtkWidget *when;
	GtkWidget *who;
	GtkWidget *column;
	GtkWidget *extra;
	g_autofree gchar *at = NULL;

	line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	at = time_text(chat, item);
	when = caption(at, "lattice-time");
	gtk_label_set_width_chars(GTK_LABEL(when), chat->time_format == LATTICE_TIME_FORMAT_12H ? 8 : 5);
	gtk_label_set_xalign(GTK_LABEL(when), 1.0f);
	gtk_widget_set_valign(when, GTK_ALIGN_START);
	gtk_widget_set_margin_top(when, 2);
	gtk_box_append(GTK_BOX(line), when);

	if (lattice_timeline_item_get_run_start(item))
		who = sender_label(item);
	else
		who = gtk_label_new(NULL);
	gtk_label_set_width_chars(GTK_LABEL(who), 14);
	gtk_label_set_max_width_chars(GTK_LABEL(who), 14);
	gtk_label_set_xalign(GTK_LABEL(who), 1.0f);
	gtk_widget_set_valign(who, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(line), who);

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(column, TRUE);
	if (lattice_timeline_item_get_reply_to(item) != NULL)
		gtk_box_append(GTK_BOX(column), reply_quote(item));
	gtk_box_append(GTK_BOX(column), content_block(chat, item));
	extra = meta_line(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	extra = reactions_bar(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	extra = thread_bar(chat, item, FALSE);
	if (extra != NULL)
		gtk_box_append(GTK_BOX(column), extra);
	gtk_box_append(GTK_BOX(line), column);
	gtk_box_append(GTK_BOX(row), line);
}

/*
 * seen_by_text:
 *
 * "Seen by A", "A and B", "A, B and C", "A, B, C and 4 more": the
 * receipts column's tooltip and accessible label.
 */
static gchar *
seen_by_text(
	LatticeGtkChat      *chat,
	const gchar * const *read_by
){
	GString *text = g_string_new("Seen by ");
	guint total;
	guint shown;
	guint i;

	total = g_strv_length((gchar **)read_by);
	shown = (total > 3) ? 3 : total;
	for (i = 0; i < shown; i++)
	{
		if (i > 0)
			g_string_append(text, (i == shown - 1 && total == shown) ? " and " : ", ");
		g_string_append(text, lattice_gtk_chat_member_name(chat, read_by[i]));
	}
	if (total > shown)
		g_string_append_printf(text, " and %u more", total - shown);
	return g_string_free(text, FALSE);
}

/*
 * fit_receipts:
 *
 * The width of a receipts column and how many of its avatars show: up to
 * LATTICE_GTK_RECEIPT_AVATARS, then "+N" (the last child, behind the
 * avatars); in a narrow window one, or only how many they are.
 */
static void
fit_receipts(
	LatticeGtkChat *chat,
	GtkWidget      *column
){
	guint total = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(column), "lattice-total"));
	GtkWidget *avatars = gtk_widget_get_first_child(column);
	GtkWidget *child;
	guint most = LATTICE_GTK_RECEIPT_AVATARS;
	guint i = 0;

	if (chat->narrow)
		most = (total > LATTICE_GTK_RECEIPT_AVATARS_NARROW) ? 0 : LATTICE_GTK_RECEIPT_AVATARS_NARROW;
	gtk_widget_set_size_request(column, lattice_gtk_zoom_px(chat->backend, chat->narrow ? LATTICE_GTK_RECEIPT_COLUMN_NARROW
	                                                                          : LATTICE_GTK_RECEIPT_COLUMN), -1);
	if (avatars == NULL)
		return;
	for (child = gtk_widget_get_first_child(avatars); child != NULL; child = gtk_widget_get_next_sibling(child), i++)
	{
		if (GTK_IS_LABEL(child))
		{
			g_autofree gchar *more = g_strdup_printf(most == 0 ? "%u" : "+%u", total > most ? total - most : 0);

			gtk_label_set_text(GTK_LABEL(child), more);
			gtk_widget_set_visible(child, total > most);
		}
		else
			gtk_widget_set_visible(child, i < most);
	}
}

/* every receipts column in @widget */
static void
fit_receipts_below(
	LatticeGtkChat *chat,
	GtkWidget      *widget
){
	GtkWidget *child;

	if (gtk_widget_has_css_class(widget, "lattice-receipts"))
	{
		fit_receipts(chat, widget);
		return;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		fit_receipts_below(chat, child);
}

/*
 * lattice_gtk_timeline_margin:
 *
 * What stays free at both sides of the messages, and of the composer.
 */
gint
lattice_gtk_timeline_margin(
	LatticeGtkChat *chat
){
	return chat->narrow ? LATTICE_GTK_ROW_MARGIN_NARROW : LATTICE_GTK_ROW_MARGIN;
}

/* every message row in @widget */
static void
fit_margins_below(
	LatticeGtkChat *chat,
	GtkWidget      *widget
){
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(widget), "lattice-item");
	GtkWidget *child;

	if (item != NULL)
	{
		fit_margins(chat, item, widget);
		return;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		fit_margins_below(chat, child);
}

/*
 * lattice_gtk_timeline_narrow_changed:
 *
 * The window became narrow or wide (chat->narrow): the rows on screen
 * follow; later ones are built for it.
 */
void
lattice_gtk_timeline_narrow_changed(
	LatticeGtkChat *chat
){
	fit_margins_below(chat, GTK_WIDGET(chat->view));
	if (chat->show_receipts)
		fit_receipts_below(chat, GTK_WIDGET(chat->view));
}

/*
 * receipts_column:
 *
 * The right edge of a row (ui.show_read_receipts): small avatars of the
 * people whose newest read receipt is this event (=read-by=; the model
 * moves each person down to the newest event they read), at most
 * LATTICE_GTK_RECEIPT_AVATARS (fewer in a narrow window), then "+N", the
 * names in the tooltip.  The
 * column keeps its width on every row, empty or not, so the messages do
 * not shift as the receipts move down.  NULL with receipts off.
 */
static GtkWidget *
receipts_column(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *column;
	GtkWidget *avatars;
	const gchar * const *read_by;
	guint total;
	guint i;

	if (!chat->show_receipts)
		return NULL;
	column = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(column, "lattice-receipts");
	fit_receipts(chat, column);
	/* never expands: an expanding child (a spacer once did) makes the
	 * column expand too, and it took half the row from the message */
	gtk_widget_set_hexpand(column, FALSE);
	gtk_widget_set_halign(column, GTK_ALIGN_END);
	gtk_widget_set_valign(column, GTK_ALIGN_END);
	gtk_widget_set_margin_start(column, 6);
	gtk_widget_set_margin_bottom(column, 2);
	read_by = lattice_timeline_item_get_read_by(item);
	if (read_by == NULL || read_by[0] == NULL)
		return column;

	total = g_strv_length((gchar **)read_by);
	{
		g_autofree gchar *tip = seen_by_text(chat, read_by);

		gtk_widget_set_tooltip_text(column, tip);
		gtk_accessible_update_property(GTK_ACCESSIBLE(column), GTK_ACCESSIBLE_PROPERTY_LABEL, tip, -1);
	}
	/* the avatars sit at the right end of the fixed-width column */
	avatars = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	gtk_widget_set_halign(avatars, GTK_ALIGN_END);
	gtk_widget_set_hexpand(avatars, TRUE);
	gtk_box_append(GTK_BOX(column), avatars);
	for (i = 0; i < total && i < LATTICE_GTK_RECEIPT_AVATARS; i++)
	{
		GtkWidget *avatar = adw_avatar_new(lattice_gtk_zoom_px(chat->backend, LATTICE_GTK_RECEIPT_AVATAR),
		                                   lattice_gtk_chat_member_name(chat, read_by[i]), TRUE);

		if (chat->show_avatars)
			lattice_gtk_media_load_avatar(chat->backend, avatar, lattice_gtk_chat_member_avatar(chat, read_by[i]));
		gtk_widget_set_valign(avatar, GTK_ALIGN_END);
		gtk_widget_add_css_class(avatar, "lattice-receipt-avatar");
		gtk_box_append(GTK_BOX(avatars), avatar);
	}
	if (total > LATTICE_GTK_RECEIPT_AVATARS_NARROW)
		gtk_box_append(GTK_BOX(avatars), caption("", "lattice-meta"));
	g_object_set_data(G_OBJECT(column), "lattice-total", GUINT_TO_POINTER(total));
	fit_receipts(chat, column);
	return column;
}

/*
 * with_receipts:
 *
 * Builds a row's content into a column of its own and puts the receipts
 * column beside it, on the right (receipts_column()); with receipts off
 * the content goes into @row as it always did.
 */
static void
with_receipts(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row,
	void               (*build)(LatticeGtkChat *chat, LatticeTimelineItem *item, GtkWidget *row)
){
	GtkWidget *receipts = receipts_column(chat, item);
	GtkWidget *line;
	GtkWidget *content;

	if (receipts == NULL)
	{
		build(chat, item, row);
		return;
	}
	line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(line, "lattice-receipts-line");
	content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_hexpand(content, TRUE);
	build(chat, item, content);
	gtk_box_append(GTK_BOX(line), content);
	gtk_box_append(GTK_BOX(line), receipts);
	gtk_box_append(GTK_BOX(row), line);
}

/* A state change ("Alice changed the topic"): one centred line. */
static void
build_state(
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	GtkWidget *label;

	label = gtk_label_new(lattice_timeline_item_get_body(item));
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
	gtk_widget_add_css_class(label, "lattice-state-event");
	gtk_widget_set_margin_top(label, 6);
	gtk_widget_set_margin_bottom(label, 6);
	gtk_box_append(GTK_BOX(row), label);
}

/* build_state() in the shape with_receipts() takes. */
static void
build_state_row(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	(void)chat;
	build_state(item, row);
}

static void
on_warning_verify(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	const gchar *user = g_object_get_data(G_OBJECT(button), "lattice-user");

	if (chat->room_id != NULL && user != NULL)
		lattice_gtk_verify_member(chat->backend, chat->room_id, user);
}

static void
on_warning_dismiss(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	LatticeSecurityCenter *security = lattice_app_get_security(chat->backend->app);
	g_autoptr(GError) error = NULL;

	if (security != NULL &&
	    !lattice_security_center_acknowledge_identity(security, g_object_get_data(G_OBJECT(button), "lattice-user"),
	                                                  &error))
		lattice_gtk_toast(chat->backend, error->message);
}

/*
 * build_warning:
 *
 * liblattice's identity-reset notice: a warning card with what happened
 * (the library's text) and two actions, verify again or acknowledge.
 */
static void
build_warning(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *row
){
	GtkWidget *card;
	GtkWidget *head;
	GtkWidget *title;
	GtkWidget *body;
	GtkWidget *actions;
	GtkWidget *button;

	card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(card, "lattice-security-warning");
	gtk_widget_set_margin_top(row, 10);
	gtk_widget_set_margin_bottom(row, 6);
	head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(head), gtk_image_new_from_icon_name("dialog-warning-symbolic"));
	title = caption("Encryption identity changed", "lattice-security-warning-title");
	gtk_box_append(GTK_BOX(head), title);
	gtk_box_append(GTK_BOX(card), head);
	body = caption(lattice_timeline_item_get_body(item), NULL);
	gtk_label_set_wrap(GTK_LABEL(body), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(body), PANGO_WRAP_WORD_CHAR);
	gtk_box_append(GTK_BOX(card), body);
	actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	button = gtk_button_new_with_label("Verify\xe2\x80\xa6");
	gtk_widget_add_css_class(button, "small");
	g_object_set_data_full(G_OBJECT(button), "lattice-user", g_strdup(lattice_timeline_item_get_sender_id(item)),
	                       g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_warning_verify), chat);
	gtk_box_append(GTK_BOX(actions), button);
	button = gtk_button_new_with_label("I understand");
	gtk_widget_add_css_class(button, "small");
	gtk_widget_add_css_class(button, "flat");
	g_object_set_data_full(G_OBJECT(button), "lattice-user", g_strdup(lattice_timeline_item_get_sender_id(item)),
	                       g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_warning_dismiss), chat);
	gtk_box_append(GTK_BOX(actions), button);
	gtk_widget_set_margin_top(actions, 4);
	gtk_box_append(GTK_BOX(card), actions);
	gtk_box_append(GTK_BOX(row), card);
}

/* ── the factory ─────────────────────────────────────────────────────── */

static void
on_setup(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkListItem *list_item;
	GtkWidget *row;
	GtkGesture *click;

	(void)factory;
	list_item = GTK_LIST_ITEM(object);
	gtk_list_item_set_activatable(list_item, FALSE);
	gtk_list_item_set_selectable(list_item, FALSE);
	gtk_list_item_set_focusable(list_item, FALSE);

	row = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	click = gtk_gesture_click_new();
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
	g_signal_connect(click, "pressed", G_CALLBACK(on_row_pressed), user_data);
	gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(click));
	lattice_gtk_touch_add_hold(row, on_row_held, user_data);
	{
		GtkEventController *motion = gtk_event_controller_motion_new();

		g_signal_connect(motion, "enter", G_CALLBACK(on_row_enter), user_data);
		g_signal_connect(motion, "leave", G_CALLBACK(on_row_leave), user_data);
		gtk_widget_add_controller(row, motion);
		g_object_set_data(G_OBJECT(row), "lattice-motion", motion);
	}
	gtk_list_item_set_child(list_item, row);
}

/* Removes every child of a row box (rows are rebuilt on each bind). */
static void
clear_box(
	GtkWidget *box
){
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

/* ── following an item that changes in place ─────────────────────────── */

/*
 * GtkListView keeps a row's widgets when items-changed puts the same
 * object back at the same position, so a model's "this row changed"
 * (an (i, 1, 1) over an object whose content changed in place) never
 * reaches bind.  Items change in place all the time: a local echo becomes
 * SENT when its remote echo arrives, an edit replaces the body, reactions
 * and receipts come and go, a room's unread count and preview change.
 * lattice_gtk_row_follow() makes a bound row watch its item's notify and
 * run the factory's bind again, once per main-loop pass.  The timeline and
 * the room list both use it.
 */
typedef struct
{
	LatticeGtkRowRebind  rebind;
	gpointer             data;
	GtkListItem         *list_item;   /* weak: the row is its child */
	GObject             *item;        /* ref */
	gulong               notify_id;
	guint                idle_id;
} RowWatch;

static void
row_watch_free(
	gpointer data
){
	RowWatch *watch;

	watch = data;
	if (watch->idle_id != 0)
		g_source_remove(watch->idle_id);
	if (watch->notify_id != 0)
		g_signal_handler_disconnect(watch->item, watch->notify_id);
	g_clear_object(&watch->item);
	g_free(watch);
}

/* The coalesced rebuild: the row again from its item's current state. */
static gboolean
row_watch_rebuild(
	gpointer data
){
	RowWatch *watch;

	watch = data;
	watch->idle_id = 0;
	if (gtk_list_item_get_item(watch->list_item) == (gpointer)watch->item)
		watch->rebind(NULL, G_OBJECT(watch->list_item), watch->data);
	return G_SOURCE_REMOVE;
}

static void
on_item_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	RowWatch *watch;

	(void)object;
	(void)pspec;
	watch = user_data;
	if (watch->idle_id == 0)
		watch->idle_id = g_idle_add(row_watch_rebuild, watch);
}

/**
 * lattice_gtk_row_follow:
 * @list_item: the list item being bound
 * @row: its child widget (holds the watch)
 * @item: the bound item
 * @rebind: the factory's bind handler, run again when @item changes
 * @data: @rebind's user data
 *
 * Called from a bind handler: from now on a change of @item rebuilds the
 * row.  Binding the same item again keeps the existing watch;
 * lattice_gtk_row_unfollow() (from unbind) drops it.
 */
void
lattice_gtk_row_follow(
	GtkListItem         *list_item,
	GtkWidget           *row,
	gpointer             item,
	LatticeGtkRowRebind  rebind,
	gpointer             data
){
	RowWatch *watch;

	watch = g_object_get_data(G_OBJECT(row), "lattice-watch");
	if (watch != NULL && watch->item == (GObject *)item)
		return;
	watch = g_new0(RowWatch, 1);
	watch->rebind = rebind;
	watch->data = data;
	watch->list_item = list_item;
	watch->item = g_object_ref(G_OBJECT(item));
	watch->notify_id = g_signal_connect(item, "notify", G_CALLBACK(on_item_notify), watch);
	g_object_set_data_full(G_OBJECT(row), "lattice-watch", watch, row_watch_free);
}

/**
 * lattice_gtk_row_unfollow:
 * @row: a row lattice_gtk_row_follow() set up
 *
 * Stops following (from the factory's unbind).
 */
void
lattice_gtk_row_unfollow(
	GtkWidget *row
){
	g_object_set_data(G_OBJECT(row), "lattice-watch", NULL);
}

static void
on_bind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	LatticeGtkChat *chat;
	GtkListItem *list_item;
	LatticeTimelineItem *item;
	GtkWidget *row;
	GtkWidget *inner;
	gboolean run_start;

	(void)factory;
	chat = user_data;
	list_item = GTK_LIST_ITEM(object);
	item = gtk_list_item_get_item(list_item);
	row = gtk_list_item_get_child(list_item);
	clear_box(row);
	g_object_set_data_full(G_OBJECT(row), "lattice-item", g_object_ref(item), g_object_unref);
	lattice_gtk_row_follow(list_item, row, item, on_bind, chat);
	lattice_gtk_cursor_bind(chat, row, item);

	/* margins reset: a recycled row may have been any kind */
	g_object_set_data(G_OBJECT(row), "lattice-own", NULL);
	fit_margins(chat, item, row);
	gtk_widget_set_margin_top(row, 0);
	gtk_widget_set_margin_bottom(row, 0);

	/* what the message holds, never wider than the list */
	inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(row), lattice_gtk_squeeze_bin_new(inner));

	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER:
		gtk_widget_set_margin_top(row, 10);
		gtk_box_append(GTK_BOX(inner), divider(lattice_timeline_item_get_body(item), "lattice-day-divider"));
		return;
	case LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER:
		gtk_widget_set_margin_top(row, 10);
		gtk_widget_set_margin_bottom(row, 2);
		gtk_box_append(GTK_BOX(inner), divider("New messages", "lattice-unread-marker"));
		return;
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
	case LATTICE_TIMELINE_ITEM_KIND_CALL:
		with_receipts(chat, item, inner, build_state_row);
		return;
	case LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING:
		build_warning(chat, item, inner);
		return;
	default:
		break;
	}

	run_start = lattice_timeline_item_get_run_start(item);
	gtk_widget_set_margin_top(row, run_start ? LATTICE_GTK_RUN_SPACING : LATTICE_GTK_MSG_SPACING);
	/* the receipts column on the right of each (receipts_column()) */
	if (chat->compact)
	{
		gtk_widget_set_margin_top(row, run_start ? 6 : 1);
		with_receipts(chat, item, inner, build_compact);
	}
	else if (lattice_timeline_item_get_is_own(item))
		with_receipts(chat, item, inner, build_own);
	else
		with_receipts(chat, item, inner, build_other);
}

static void
on_unbind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkWidget *row;

	(void)factory;
	(void)user_data;
	row = gtk_list_item_get_child(GTK_LIST_ITEM(object));
	if (row != NULL)
	{
		clear_box(row);
		lattice_gtk_row_unfollow(row);
		gtk_widget_remove_css_class(row, "lattice-row-cursor");
		g_object_set_data(G_OBJECT(row), "lattice-item", NULL);
	}
}

/*
 * lattice_gtk_timeline_factory_new:
 *
 * The transcript's row factory.  Rows are rebuilt on every bind: only
 * the rows on screen exist, and the model rebinds exactly the rows that
 * changed.
 */
GtkListItemFactory *
lattice_gtk_timeline_factory_new(
	LatticeGtkChat *chat
){
	GtkListItemFactory *factory;

	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), chat);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), chat);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), chat);
	return factory;
}

/* ── make gui-smoke: a room whose media is hidden ────────────────────── */

/* How many widgets of class @cls are under @widget; the first in @first. */
static guint
count_class(
	GtkWidget    *widget,
	const gchar  *cls,
	GtkWidget   **first
){
	GtkWidget *child;
	guint n = gtk_widget_has_css_class(widget, cls) ? 1 : 0;

	if (n > 0 && first != NULL && *first == NULL)
		*first = widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		n += count_class(child, cls, first);
	return n;
}

static gboolean
media_smoke_step(
	gpointer user_data
){
	static guint step;
	LatticeGtkBackend *self = user_data;
	GtkWidget *view = GTK_WIDGET(self->chat->view);
	GtkWidget *card = NULL;
	guint shown = count_class(view, "lattice-media", NULL);
	guint hidden = count_class(view, "lattice-media-hidden", &card);

	g_print("gui-smoke: media %s: %s shown, %s hidden\n", step == 0 ? "at first" : step == 1 ? "hidden" : step == 2
	        ? "after Show" : "shown again", shown == 0 ? "none" : "some", hidden == 0 ? "none" : "some");
	switch (step++)
	{
	case 0:
		(void)lattice_app_set_room_media_hidden(self->app, self->chat->room_id, TRUE, NULL);
		return G_SOURCE_CONTINUE;
	case 1:
		if (card != NULL)
			g_signal_emit_by_name(gtk_widget_get_last_child(card), "clicked");
		return G_SOURCE_CONTINUE;
	case 2:
		(void)lattice_app_set_room_media_hidden(self->app, self->chat->room_id, FALSE, NULL);
		return G_SOURCE_CONTINUE;
	default:
		return G_SOURCE_REMOVE;
	}
}

/*
 * lattice_gtk_timeline_smoke_media:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_MEDIA=1, --demo): hides the open
 * room's media, shows one picture with its button, and shows all again.
 */
void
lattice_gtk_timeline_smoke_media(
	LatticeGtkBackend *self
){
	g_timeout_add(900, media_smoke_step, self);
}
