/* lattice-gtk-emoji.c - custom emoji: beside the emoji chooser, and the dialog that adds and removes them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTK's emoji chooser knows Unicode only.  Its popover gets a strip at the
 * bottom with the room's custom emoji (a click writes ":name:") and a
 * button that opens the dialog: a picture, its name, for whom, and under it
 * the emoji there are, each with a button that removes it.  What a picture
 * may be, what a name may be and who may change a room's emoji is the
 * library's (lattice_account_add_emoji_async()).
 */

#include "lattice-gtk-private.h"

#define VIEW_KEY   "lattice-emoji-view"
#define STRIP_KEY  "lattice-emoji-strip"
#define ADD_KEY    "lattice-emoji-add"

/* what the strip and the dialog show at most; ":" completion and M-x
 * remove-emoji have them all */
#define STRIP_MAX (60)
#define ROWS_MAX  (300)

#define THUMB_SIZE   (24)
#define PREVIEW_SIZE (48)

typedef struct
{
	LatticeGtkBackend *backend;     /* ref */
	LatticeAccount    *account;     /* ref: the one shown when it opened */
	gchar             *room_id;     /* or NULL */
	gchar             *path;        /* the picture chosen */
	gboolean           closed;
	gboolean           busy;
	AdwDialog         *dialog;
	GtkWidget         *picture;     /* AdwActionRow */
	GtkWidget         *preview;     /* its prefix, or NULL */
	GtkWidget         *name;        /* AdwEntryRow */
	GtkWidget         *whom;        /* AdwComboRow */
	GtkWidget         *add;
	GtkWidget         *status;
	GtkWidget         *lists;       /* a box of AdwPreferencesGroup */
} EmojiView;

static void
view_free(
	gpointer data
){
	EmojiView *view = data;

	g_object_unref(view->backend);
	g_object_unref(view->account);
	g_free(view->room_id);
	g_free(view->path);
	g_free(view);
}

/* The view of a dialog an answer came back to, or NULL once it is closed. */
static EmojiView *
view_of(
	AdwDialog *dialog
){
	EmojiView *view = g_object_get_data(G_OBJECT(dialog), VIEW_KEY);

	return view != NULL && !view->closed ? view : NULL;
}

static void
say(
	EmojiView   *view,
	const gchar *text
){
	gtk_label_set_text(GTK_LABEL(view->status), text != NULL ? text : "");
	gtk_widget_set_visible(view->status, text != NULL);
}

static void
update_add(
	EmojiView *view
){
	const gchar *name = gtk_editable_get_text(GTK_EDITABLE(view->name));

	gtk_widget_set_sensitive(view->add, !view->busy && view->path != NULL &&
	                         lattice_sticker_validate_shortcode(name, NULL));
	if (*name != '\0' && !lattice_sticker_validate_shortcode(name, NULL))
		gtk_widget_add_css_class(view->name, "error");
	else
		gtk_widget_remove_css_class(view->name, "error");
}

static void
set_picture(
	EmojiView   *view,
	const gchar *path
){
	g_autofree gchar *base = path != NULL ? g_path_get_basename(path) : NULL;
	g_autofree gchar *shown = base != NULL ? g_filename_display_name(base) : NULL;

	g_free(view->path);
	view->path = g_strdup(path);
	if (view->preview != NULL)
		adw_action_row_remove(ADW_ACTION_ROW(view->picture), view->preview);
	view->preview = path != NULL ? lattice_gtk_stickers_thumbnail(view->backend, path, PREVIEW_SIZE) : NULL;
	if (view->preview != NULL)
		adw_action_row_add_prefix(ADW_ACTION_ROW(view->picture), view->preview);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(view->picture),
	                            shown != NULL ? shown : "PNG, JPEG, GIF or WebP; square ones look best");
	update_add(view);
}

/* ── adding ──────────────────────────────────────────────────────────── */

static void
on_picture_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	(void)source;
	if (view == NULL)
		return;
	path = lattice_gtk_file_fetch_finish(view->backend, result, &error);
	if (path == NULL)
	{
		say(view, error->message);
		return;
	}
	say(view, NULL);
	/* a name typed already stays */
	if (*gtk_editable_get_text(GTK_EDITABLE(view->name)) == '\0')
	{
		g_autofree gchar *name = lattice_sticker_suggest_shortcode(path);

		gtk_editable_set_text(GTK_EDITABLE(view->name), name);
	}
	set_picture(view, path);
}

static void
on_picture_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, &error);
	EmojiView *view = view_of(dialog);

	if (view == NULL)
		return;
	if (file != NULL)
		lattice_gtk_file_fetch_async(file, on_picture_fetched, g_steal_pointer(&dialog));
	else if (g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_FAILED))
		say(view, "No file could be chosen");
}

static void
on_choose_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;
	g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
	g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);

	(void)button;
	gtk_file_dialog_set_title(chooser, "Picture for the emoji");
	gtk_file_filter_set_name(filter, "Pictures");
	gtk_file_filter_add_mime_type(filter, "image/png");
	gtk_file_filter_add_mime_type(filter, "image/jpeg");
	gtk_file_filter_add_mime_type(filter, "image/gif");
	gtk_file_filter_add_mime_type(filter, "image/webp");
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_filters(chooser, G_LIST_MODEL(filters));
	gtk_file_dialog_open(chooser, GTK_WINDOW(view->backend->window), NULL, on_picture_chosen,
	                     g_object_ref(view->dialog));
}

static void
on_added(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error);

	if (view == NULL)
	{
		/* closed meanwhile: the window says it */
		EmojiView *gone = g_object_get_data(G_OBJECT(dialog), VIEW_KEY);

		if (gone != NULL)
			lattice_gtk_toast(gone->backend, ok ? "Emoji added" : error->message);
		return;
	}
	view->busy = FALSE;
	if (ok)
	{
		g_autofree gchar *text = g_strdup_printf("Added. Write :%s: in a message to use it.",
		                                         gtk_editable_get_text(GTK_EDITABLE(view->name)));

		say(view, text);
		gtk_editable_set_text(GTK_EDITABLE(view->name), "");
		set_picture(view, NULL);
	}
	else
		say(view, error->message);
	update_add(view);
}

static void
add(
	EmojiView *view
){
	gboolean room = gtk_widget_get_visible(view->whom) && adw_combo_row_get_selected(ADW_COMBO_ROW(view->whom)) == 1;

	if (!gtk_widget_get_sensitive(view->add))
		return;
	view->busy = TRUE;
	update_add(view);
	say(view, "Adding\xe2\x80\xa6");
	lattice_account_add_emoji_async(view->account, room ? view->room_id : NULL,
	                                gtk_editable_get_text(GTK_EDITABLE(view->name)), view->path, NULL, on_added,
	                                g_object_ref(view->dialog));
}

/* ── removing ────────────────────────────────────────────────────────── */

static void
on_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error);

	if (view != NULL)
		say(view, ok ? "Emoji removed" : error->message);
}

static void
on_remove_response(
	AdwAlertDialog *question,
	const gchar    *response,
	gpointer        user_data
){
	AdwDialog *dialog = user_data;
	EmojiView *view = view_of(dialog);

	if (view == NULL || g_strcmp0(response, "remove") != 0)
		return;
	lattice_account_remove_emoji_async(view->account, g_object_get_data(G_OBJECT(question), "lattice-room"),
	                                   g_object_get_data(G_OBJECT(question), "lattice-state-key"),
	                                   g_object_get_data(G_OBJECT(question), "lattice-shortcode"), NULL, on_removed,
	                                   g_object_ref(dialog));
}

static void
on_remove_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;
	const gchar *shortcode = g_object_get_data(G_OBJECT(button), "lattice-shortcode");
	const gchar *room = g_object_get_data(G_OBJECT(button), "lattice-room");
	g_autofree gchar *title = g_strdup_printf("Remove :%s:?", shortcode);
	AdwDialog *question;

	question = adw_alert_dialog_new(title, room != NULL
	                                ? "Nobody in this room can use it any more. Messages that have it keep it."
	                                : "You can no longer use it. Messages that have it keep it.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(question), "cancel", "Cancel", "remove", "Remove", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(question), "remove", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(question), "cancel");
	g_object_set_data_full(G_OBJECT(question), "lattice-shortcode", g_strdup(shortcode), g_free);
	g_object_set_data_full(G_OBJECT(question), "lattice-room", g_strdup(room), g_free);
	g_object_set_data_full(G_OBJECT(question), "lattice-state-key",
	                       g_strdup(g_object_get_data(G_OBJECT(button), "lattice-state-key")), g_free);
	g_signal_connect_object(question, "response", G_CALLBACK(on_remove_response), view->dialog, 0);
	adw_dialog_present(question, view->backend->window);
}

static void
fill_lists(
	EmojiView *view
){
	g_autoptr(GListModel) packs = NULL;
	GtkWidget *child;
	guint shown = 0;
	guint i;
	guint k;

	if (view->closed)
		return;
	while ((child = gtk_widget_get_first_child(view->lists)) != NULL)
		gtk_box_remove(GTK_BOX(view->lists), child);
	packs = lattice_account_list_own_emoji(view->account, view->room_id);
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
		gboolean room = lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM;
		GtkWidget *group = NULL;

		for (k = 0; k < g_list_model_get_n_items(stickers) && shown < ROWS_MAX; k++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);
			const gchar *shortcode = lattice_sticker_get_shortcode(sticker);
			g_autofree gchar *title = NULL;
			GtkWidget *row;
			GtkWidget *remove;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0)
				continue;
			if (group == NULL)
			{
				/* a group's title is markup, and a pack's name is a stranger's */
				g_autofree gchar *name = g_markup_escape_text(lattice_sticker_pack_get_display_name(pack), -1);

				group = adw_preferences_group_new();
				adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), room ? name : "Your emoji");
				if (room)
					adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group), "For everyone in this room");
				gtk_box_append(GTK_BOX(view->lists), group);
			}
			title = g_strdup_printf(":%s:", shortcode);
			row = adw_action_row_new();
			adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
			adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
			adw_action_row_add_prefix(ADW_ACTION_ROW(row),
			                          lattice_gtk_stickers_thumbnail(view->backend, lattice_sticker_get_url(sticker),
			                                                         THUMB_SIZE));
			remove = gtk_button_new_from_icon_name("user-trash-symbolic");
			gtk_widget_add_css_class(remove, "flat");
			gtk_widget_set_valign(remove, GTK_ALIGN_CENTER);
			gtk_widget_set_tooltip_text(remove, "Remove this emoji");
			g_object_set_data_full(G_OBJECT(remove), "lattice-shortcode", g_strdup(shortcode), g_free);
			if (room)
			{
				g_object_set_data_full(G_OBJECT(remove), "lattice-room",
				                       g_strdup(lattice_sticker_pack_get_room_id(pack)), g_free);
				g_object_set_data_full(G_OBJECT(remove), "lattice-state-key",
				                       g_strdup(lattice_sticker_pack_get_state_key(pack)), g_free);
			}
			g_signal_connect(remove, "clicked", G_CALLBACK(on_remove_clicked), view);
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), remove);
			adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
			shown++;
		}
	}
}

/* ── the dialog ──────────────────────────────────────────────────────── */

static void
on_packs_changed(
	AdwDialog *dialog
){
	EmojiView *view = view_of(dialog);

	if (view != NULL)
		fill_lists(view);
}

static void
on_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	EmojiView *view = user_data;

	(void)dialog;
	view->closed = TRUE;
}

/*
 * lattice_gtk_emoji_dialog:
 *
 * Adds and removes custom emoji: the user's own, and those of @chat's room
 * when the library lets the user change them.
 */
void
lattice_gtk_emoji_dialog(
	LatticeGtkChat *chat
){
	static const gchar *const whom[] = { "Only me, in every room", "Everyone in this room", NULL };
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);
	g_autoptr(GtkStringList) choices = NULL;
	EmojiView *view;
	GtkWidget *toolbar;
	GtkWidget *box;
	GtkWidget *group;
	GtkWidget *button;

	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		lattice_gtk_toast(chat->backend, "Custom emoji need a signed-in account");
		return;
	}
	view = g_new0(EmojiView, 1);
	view->backend = g_object_ref(chat->backend);
	view->account = g_object_ref(account);
	view->room_id = g_strdup(chat->room_id);
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Custom emoji");
	adw_dialog_set_content_width(view->dialog, 460);
	g_object_set_data_full(G_OBJECT(view->dialog), VIEW_KEY, view, view_free);

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Add an emoji");
	view->picture = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(view->picture), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->picture), "Picture");
	button = gtk_button_new_with_label("Choose\xe2\x80\xa6");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", G_CALLBACK(on_choose_clicked), view);
	adw_action_row_add_suffix(ADW_ACTION_ROW(view->picture), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->picture);
	view->name = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->name), "Name (letters, digits, - _ + .)");
	g_signal_connect_swapped(view->name, "changed", G_CALLBACK(update_add), view);
	g_signal_connect_swapped(view->name, "entry-activated", G_CALLBACK(add), view);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->name);
	choices = gtk_string_list_new(whom);
	view->whom = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->whom), "For");
	adw_combo_row_set_model(ADW_COMBO_ROW(view->whom), G_LIST_MODEL(choices));
	gtk_widget_set_visible(view->whom, view->room_id != NULL &&
	                       lattice_account_can_publish_room_pack(account, view->room_id));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->whom);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 18);
	gtk_box_append(GTK_BOX(box), group);
	view->status = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(view->status), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(view->status), PANGO_WRAP_WORD_CHAR);
	gtk_box_append(GTK_BOX(box), view->status);
	view->add = gtk_button_new_with_label("Add emoji");
	gtk_widget_add_css_class(view->add, "suggested-action");
	gtk_widget_add_css_class(view->add, "pill");
	gtk_widget_set_halign(view->add, GTK_ALIGN_CENTER);
	g_signal_connect_swapped(view->add, "clicked", G_CALLBACK(add), view);
	gtk_box_append(GTK_BOX(box), view->add);
	view->lists = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	gtk_box_append(GTK_BOX(box), view->lists);

	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), lattice_gtk_dialog_scroller_new(box));
	adw_dialog_set_child(view->dialog, toolbar);
	lattice_gtk_dialog_allow_narrow(view->dialog);

	say(view, NULL);
	set_picture(view, NULL);
	fill_lists(view);
	g_signal_connect_object(lattice_account_get_emote_packs(account, view->room_id), "items-changed",
	                        G_CALLBACK(on_packs_changed), view->dialog, G_CONNECT_SWAPPED);
	g_signal_connect(view->dialog, "closed", G_CALLBACK(on_closed), view);
	adw_dialog_present(view->dialog, chat->backend->window);
}

/* ── beside the emoji chooser ────────────────────────────────────────── */

static void
on_strip_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	gtk_text_buffer_insert_at_cursor(chat->buffer, g_object_get_data(G_OBJECT(button), "lattice-text"), -1);
	lattice_gtk_composer_focus(chat);
}

static void
on_add_clicked(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	lattice_gtk_emoji_dialog(user_data);
}

/* The chooser opens: the packs may have changed since, and the room. */
static void
on_chooser_shown(
	GtkWidget *chooser,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	GtkWidget *strip = g_object_get_data(G_OBJECT(chooser), STRIP_KEY);
	GtkWidget *button = g_object_get_data(G_OBJECT(chooser), ADD_KEY);
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);
	g_autoptr(GListModel) packs = NULL;
	GtkWidget *child;
	guint shown = 0;
	guint i;
	guint k;

	while ((child = gtk_widget_get_first_child(strip)) != NULL)
		gtk_box_remove(GTK_BOX(strip), child);
	if (chat->room_id != NULL)
		packs = lattice_app_get_sticker_packs(chat->backend->app, chat->room_id, LATTICE_STICKER_USAGE_EMOTICON);
	for (i = 0; packs != NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);

		for (k = 0; k < g_list_model_get_n_items(stickers) && shown < STRIP_MAX; k++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);
			g_autofree gchar *name = NULL;
			GtkWidget *item;

			/* only one the server has can be in a message */
			if (lattice_sticker_get_url(sticker) == NULL ||
			    (lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0)
				continue;
			name = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker));
			item = gtk_button_new();
			gtk_button_set_child(GTK_BUTTON(item), lattice_gtk_stickers_thumbnail(chat->backend,
			                                                                     lattice_sticker_get_url(sticker),
			                                                                     THUMB_SIZE));
			gtk_widget_add_css_class(item, "flat");
			gtk_widget_set_tooltip_text(item, name);
			gtk_accessible_update_property(GTK_ACCESSIBLE(item), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
			g_object_set_data_full(G_OBJECT(item), "lattice-text", g_strconcat(name, " ", NULL), g_free);
			g_signal_connect(item, "clicked", G_CALLBACK(on_strip_clicked), chat);
			gtk_box_append(GTK_BOX(strip), item);
			shown++;
		}
	}
	gtk_widget_set_visible(gtk_widget_get_ancestor(strip, GTK_TYPE_SCROLLED_WINDOW), shown > 0);
	gtk_widget_set_visible(button, account != NULL && lattice_account_get_signed_in(account));
}

/*
 * lattice_gtk_emoji_extend_chooser:
 *
 * Puts the room's custom emoji and "Add emoji" under @chooser's own.
 */
void
lattice_gtk_emoji_extend_chooser(
	LatticeGtkChat *chat,
	GtkWidget      *chooser
){
	GtkWidget *own = gtk_popover_get_child(GTK_POPOVER(chooser));
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *strip;
	GtkWidget *button;

	if (own == NULL)
		return;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	strip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), strip);
	button = gtk_button_new_with_label("Add emoji\xe2\x80\xa6");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_tooltip_text(button, "Make an emoji of a picture, or remove one");
	g_signal_connect(button, "clicked", G_CALLBACK(on_add_clicked), chat);

	g_object_ref(own);
	gtk_popover_set_child(GTK_POPOVER(chooser), NULL);
	gtk_box_append(GTK_BOX(box), own);
	g_object_unref(own);
	gtk_widget_set_vexpand(own, TRUE);
	gtk_box_append(GTK_BOX(box), scroller);
	gtk_box_append(GTK_BOX(box), button);
	gtk_popover_set_child(GTK_POPOVER(chooser), box);
	g_object_set_data(G_OBJECT(chooser), STRIP_KEY, strip);
	g_object_set_data(G_OBJECT(chooser), ADD_KEY, button);
	g_signal_connect(chooser, "show", G_CALLBACK(on_chooser_shown), chat);
}
