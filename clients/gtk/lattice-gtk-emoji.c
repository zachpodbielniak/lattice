/* lattice-gtk-emoji.c - custom emoji: beside the emoji chooser, and the dialog that adds and removes them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GTK's emoji chooser knows Unicode only.  Its popover gets a strip at the
 * bottom with the room's custom emoji (a click writes ":name:") and a
 * button that opens the dialog: pictures, each with its name, and under
 * them the emoji there are, each with a button that removes it.  What is
 * added is for everyone in the room, where the user may change its emoji;
 * their own from before can be shared with the room, and their copies of
 * what the room has, too, be removed.  What
 * a picture may be, what a name may be and who may change a room's emoji is
 * the library's (lattice_account_add_emojis_async()).
 */

#include "lattice-gtk-private.h"

#include <string.h>

#define VIEW_KEY   "lattice-emoji-view"
#define STRIP_KEY  "lattice-emoji-strip"

/* what the strip and the dialog show at most; ":" completion and M-x
 * remove-emoji have them all */
#define STRIP_MAX (300)
/* how tall the chooser's own emoji and these get before they scroll: the
 * same for both.  What few custom ones leave, the chooser's own get. */
#define HALF_HEIGHT (222)
/* looked through for them: some have no picture on the server */
#define STRIP_SEARCH_MAX (500)
#define ROWS_MAX  (300)
/* the names a question lists before "and N more" */
#define NAMES_MAX (12)

#define THUMB_SIZE   (24)
#define PREVIEW_SIZE (48)

/* what is under an emoji chooser */
typedef struct
{
	GtkWidget             *box;     /* the custom emoji */
	GtkWidget             *add;     /* "Add emoji" */
	GtkWidget             *own;     /* the chooser's own content */
	GtkWidget             *stock;   /* what its own emoji scroll in, or NULL */
	GtkWidget             *search;  /* the chooser's own search field, or NULL */
	LatticeGtkEmojiPicked  picked;
} Strip;

/* a picture chosen, not added yet */
typedef struct
{
	gchar     *path;
	GtkWidget *row;                 /* AdwEntryRow: its name */
} Chosen;

/* files a dialog gave, fetched one after the other to keep their order */
typedef struct
{
	AdwDialog  *dialog;             /* ref */
	GListModel *files;              /* ref */
	guint       at;
	gboolean    failed;             /* the status says why */
} Fetch;

typedef struct
{
	LatticeGtkBackend *backend;     /* ref */
	LatticeAccount    *account;     /* ref: the one shown when it opened */
	gchar             *room_id;     /* or NULL */
	GPtrArray         *chosen;      /* Chosen */
	gboolean           closed;
	gboolean           busy;
	gboolean           adding;      /* busy with lattice_account_add_emojis_async() */
	gboolean           comparing;   /* busy with lattice_account_compare_emoji_async() */
	GHashTable        *open;        /* the packs whose list was opened or closed by hand: id -> GINT */
	AdwDialog         *dialog;
	GtkWidget         *choose;
	GtkWidget         *names;       /* AdwPreferencesGroup: the rows of @chosen */
	GtkWidget         *add_group;   /* its description says for whom */
	GtkWidget         *add;
	GtkWidget         *taken;       /* a box: names that are taken, and a way out */
	GtkWidget         *taken_text;
	GtkWidget         *progress;
	GtkWidget         *status;
	GtkWidget         *lists;       /* a box of AdwPreferencesGroup */
	AdwDialog         *question;    /* weak: ask_names()'s, for make gui-smoke */
} EmojiView;

static void
chosen_free(
	gpointer data
){
	Chosen *one = data;

	g_free(one->path);
	g_free(one);
}

static void
view_free(
	gpointer data
){
	EmojiView *view = data;

	g_clear_weak_pointer(&view->question);
	g_object_unref(view->backend);
	g_object_unref(view->account);
	g_free(view->room_id);
	g_ptr_array_unref(view->chosen);
	g_hash_table_unref(view->open);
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

static const gchar *
chosen_name(
	const Chosen *one
){
	return gtk_editable_get_text(GTK_EDITABLE(one->row));
}

/* Whether a picture other than @not has the name. */
static gboolean
name_chosen(
	EmojiView    *view,
	const gchar  *name,
	const Chosen *not
){
	guint i;

	for (i = 0; i < view->chosen->len; i++)
	{
		const Chosen *one = g_ptr_array_index(view->chosen, i);

		if (one != not && strcmp(chosen_name(one), name) == 0)
			return TRUE;
	}
	return FALSE;
}

/* Whether the emoji are for the room: always, where the user may. */
static gboolean
for_room(
	EmojiView *view
){
	return view->room_id != NULL && lattice_account_can_publish_room_pack(view->account, view->room_id);
}

/* The pack the pictures go into, as far as it is known here, or NULL when
 * there is none yet. */
static LatticeStickerPack *
target_pack(
	EmojiView *view
){
	g_autoptr(GListModel) packs = lattice_account_list_own_emoji(view->account, view->room_id);
	gboolean room = for_room(view);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);

		if (room ? lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM &&
		           g_strcmp0(lattice_sticker_pack_get_state_key(pack), "") == 0
		         : lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_USER)
			return g_steal_pointer(&pack);
	}
	return NULL;
}

static void
update_add(
	EmojiView *view
){
	g_autoptr(LatticeStickerPack) pack = NULL;
	g_autofree gchar *label = NULL;
	gboolean good = view->chosen->len > 0;
	guint taken = 0;
	guint i;

	/* while they are added their names turn up in the pack: not taken */
	if (view->chosen->len > 0 && !view->adding)
		pack = target_pack(view);
	for (i = 0; i < view->chosen->len; i++)
	{
		const Chosen *one = g_ptr_array_index(view->chosen, i);
		const gchar *name = chosen_name(one);

		if (pack != NULL && lattice_sticker_pack_lookup(pack, name) != NULL)
		{
			gtk_widget_add_css_class(one->row, "error");
			good = FALSE;
			taken++;
		}
		else if (lattice_sticker_validate_shortcode(name, NULL) && !name_chosen(view, name, one))
			gtk_widget_remove_css_class(one->row, "error");
		else
		{
			gtk_widget_add_css_class(one->row, "error");
			good = FALSE;
		}
	}
	label = view->chosen->len > 1 ? g_strdup_printf("Add %u emoji", view->chosen->len) : g_strdup("Add emoji");
	gtk_button_set_label(GTK_BUTTON(view->add), label);
	gtk_widget_set_sensitive(view->add, good && !view->busy);
	gtk_widget_set_sensitive(view->choose, !view->busy);
	gtk_widget_set_sensitive(view->names, !view->busy);
	gtk_widget_set_sensitive(view->lists, !view->busy);
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(view->add_group),
		for_room(view) ? "For everyone in this room. You can use them in all your rooms."
		: view->room_id != NULL ? "For you alone, in every room: you are not allowed to change this room's emoji. "
		                          "Everyone sees them when you send them."
		: "For you, in every room. Everyone sees them when you send them.");
	gtk_widget_set_visible(view->names, view->chosen->len > 0);
	if (taken > 0)
	{
		const gchar *where = for_room(view) ? "This room has" : "You have";
		g_autofree gchar *text = taken == 1
			? g_strdup_printf("%s an emoji of one of these names already.", where)
			: g_strdup_printf("%s emoji of %u of these names already.", where, taken);

		gtk_label_set_text(GTK_LABEL(view->taken_text), text);
	}
	gtk_widget_set_visible(view->taken, taken > 0);
	gtk_widget_set_sensitive(view->taken, !view->busy);
}

/* ── the pictures chosen ─────────────────────────────────────────────── */

static void
add(
	EmojiView *view
);

static void
drop_chosen(
	EmojiView *view,
	guint      at
){
	const Chosen *one = g_ptr_array_index(view->chosen, at);

	adw_preferences_group_remove(ADW_PREFERENCES_GROUP(view->names), one->row);
	g_ptr_array_remove_index(view->chosen, at);
}

static void
on_drop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;
	GtkWidget *row = gtk_widget_get_ancestor(GTK_WIDGET(button), ADW_TYPE_ENTRY_ROW);
	guint i;

	for (i = 0; i < view->chosen->len; i++)
	{
		const Chosen *one = g_ptr_array_index(view->chosen, i);

		if (one->row == row)
		{
			drop_chosen(view, i);
			break;
		}
	}
	update_add(view);
}

/* "Leave them out": the pictures whose names are taken. */
static void
on_leave_out_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;
	g_autoptr(LatticeStickerPack) pack = target_pack(view);
	guint i;

	(void)button;
	for (i = view->chosen->len; pack != NULL && i > 0; i--)
		if (lattice_sticker_pack_lookup(pack, chosen_name(g_ptr_array_index(view->chosen, i - 1))) != NULL)
			drop_chosen(view, i - 1);
	update_add(view);
}

/* One more picture, named after its file; one chosen already stays as it
 * is.  Returns %FALSE when there is room for no more. */
static gboolean
add_chosen(
	EmojiView   *view,
	const gchar *path
){
	g_autofree gchar *base = g_path_get_basename(path);
	g_autofree gchar *shown = g_filename_display_name(base);
	g_autofree gchar *suggested = lattice_sticker_suggest_shortcode(path);
	g_autofree gchar *name = g_strdup(suggested);
	Chosen *one;
	GtkWidget *button;
	guint i;

	for (i = 0; i < view->chosen->len; i++)
	{
		if (strcmp(((const Chosen *)g_ptr_array_index(view->chosen, i))->path, path) == 0)
			return TRUE;
	}
	if (view->chosen->len >= LATTICE_ACCOUNT_MAX_NEW_EMOJI)
		return FALSE;
	/* "cat.png" and "cat.gif" are two emoji */
	for (i = 2; name_chosen(view, name, NULL); i++)
	{
		g_free(name);
		name = g_strdup_printf("%s_%u", suggested, i);
	}
	one = g_new0(Chosen, 1);
	one->path = g_strdup(path);
	one->row = adw_entry_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(one->row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(one->row), shown);
	gtk_editable_set_text(GTK_EDITABLE(one->row), name);
	adw_entry_row_add_prefix(ADW_ENTRY_ROW(one->row),
	                         lattice_gtk_stickers_thumbnail(view->backend, path, PREVIEW_SIZE));
	button = gtk_button_new_from_icon_name("window-close-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, "Leave this picture out");
	g_signal_connect(button, "clicked", G_CALLBACK(on_drop_clicked), view);
	adw_entry_row_add_suffix(ADW_ENTRY_ROW(one->row), button);
	g_ptr_array_add(view->chosen, one);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(view->names), one->row);
	g_signal_connect_swapped(one->row, "changed", G_CALLBACK(update_add), view);
	g_signal_connect_swapped(one->row, "entry-activated", G_CALLBACK(add), view);
	return TRUE;
}

static void
fetch_free(
	Fetch *fetch
){
	g_object_unref(fetch->dialog);
	g_object_unref(fetch->files);
	g_free(fetch);
}

static void
fetch_next(
	Fetch *fetch
);

static void
on_picture_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fetch *fetch = user_data;
	EmojiView *view = view_of(fetch->dialog);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;

	(void)source;
	if (view == NULL)
	{
		fetch_free(fetch);
		return;
	}
	path = lattice_gtk_file_fetch_finish(view->backend, result, &error);
	if (path == NULL)
	{
		say(view, error->message);
		fetch->failed = TRUE;
	}
	else if (!add_chosen(view, path))
	{
		g_autofree gchar *text = g_strdup_printf("At most %d emoji can be added at once; the other pictures were "
		                                         "left out.", LATTICE_ACCOUNT_MAX_NEW_EMOJI);

		say(view, text);
		fetch->failed = TRUE;
		fetch->at = g_list_model_get_n_items(fetch->files);
	}
	fetch_next(fetch);
}

static void
fetch_next(
	Fetch *fetch
){
	EmojiView *view = view_of(fetch->dialog);
	g_autoptr(GFile) file = g_list_model_get_item(fetch->files, fetch->at);

	if (view != NULL && file != NULL)
	{
		fetch->at++;
		lattice_gtk_file_fetch_async(file, on_picture_fetched, fetch);
		return;
	}
	if (view != NULL)
	{
		view->busy = FALSE;
		if (!fetch->failed)
			say(view, NULL);
		update_add(view);
	}
	fetch_free(fetch);
}

static void
on_pictures_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GListModel) files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, &error);
	EmojiView *view = view_of(dialog);

	if (view == NULL || view->busy)
		return;
	if (files != NULL)
	{
		Fetch *fetch = g_new0(Fetch, 1);

		fetch->dialog = g_steal_pointer(&dialog);
		fetch->files = g_steal_pointer(&files);
		/* nothing is added while pictures still come in */
		view->busy = TRUE;
		update_add(view);
		fetch_next(fetch);
	}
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
	gtk_file_dialog_set_title(chooser, "Pictures for the emoji");
	gtk_file_filter_set_name(filter, "Pictures");
	gtk_file_filter_add_mime_type(filter, "image/png");
	gtk_file_filter_add_mime_type(filter, "image/jpeg");
	gtk_file_filter_add_mime_type(filter, "image/gif");
	gtk_file_filter_add_mime_type(filter, "image/webp");
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_filters(chooser, G_LIST_MODEL(filters));
	gtk_file_dialog_open_multiple(chooser, GTK_WINDOW(view->backend->window), NULL, on_pictures_chosen,
	                              g_object_ref(view->dialog));
}

/* ── adding ──────────────────────────────────────────────────────────── */

/* So many of the pictures are uploaded. */
static void
on_progress(
	LatticeAccount *account,
	guint           done,
	guint           total,
	gpointer        user_data
){
	EmojiView *view = view_of(user_data);
	g_autofree gchar *text = NULL;

	(void)account;
	if (view == NULL || (!view->adding && !view->comparing) || total == 0)
		return;
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(view->progress), (gdouble)MIN(done, total) / total);
	if (view->comparing)
		text = g_strdup_printf("Compared %u of %u pictures\xe2\x80\xa6", MIN(done, total), total);
	else if (done < total)
		text = g_strdup_printf("Uploading %u of %u\xe2\x80\xa6", done + 1, total);
	say(view, text != NULL ? text : "Saving\xe2\x80\xa6");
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
	view->adding = FALSE;
	gtk_widget_set_visible(view->progress, FALSE);
	if (ok)
	{
		const gchar *name = chosen_name(g_ptr_array_index(view->chosen, 0));
		g_autofree gchar *text = view->chosen->len == 1
			? g_strdup_printf("Added. Write :%s: in a message to use it.", name)
			: g_strdup_printf("%u emoji added. Write :%s: in a message to use the first.", view->chosen->len, name);

		say(view, text);
		while (view->chosen->len > 0)
			drop_chosen(view, view->chosen->len - 1);
	}
	else
		say(view, error->message);
	update_add(view);
}

static void
add(
	EmojiView *view
){
	gboolean room = for_room(view);
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GPtrArray) paths = NULL;
	guint i;

	if (!gtk_widget_get_sensitive(view->add))
		return;
	names = g_ptr_array_new_with_free_func(g_free);
	paths = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < view->chosen->len; i++)
	{
		const Chosen *one = g_ptr_array_index(view->chosen, i);

		g_ptr_array_add(names, g_strdup(chosen_name(one)));
		g_ptr_array_add(paths, g_strdup(one->path));
	}
	g_ptr_array_add(names, NULL);
	g_ptr_array_add(paths, NULL);
	view->busy = TRUE;
	view->adding = TRUE;
	update_add(view);
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(view->progress), 0);
	gtk_widget_set_visible(view->progress, TRUE);
	say(view, view->chosen->len > 1 ? "Checking the pictures\xe2\x80\xa6" : "Checking the picture\xe2\x80\xa6");
	lattice_account_add_emojis_async(view->account, room ? view->room_id : NULL,
	                                 (const gchar * const *)names->pdata, (const gchar * const *)paths->pdata, NULL,
	                                 on_added, g_object_ref(view->dialog));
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

/* A list was opened or closed: it stays so when the lists are made again. */
static void
on_list_toggled(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	EmojiView *view = user_data;

	(void)pspec;
	g_hash_table_replace(view->open, g_strdup(g_object_get_data(row, "lattice-pack")),
	                     GINT_TO_POINTER(adw_expander_row_get_expanded(ADW_EXPANDER_ROW(row))));
}

static guint
count_emoji(
	LatticeStickerPack *pack
){
	GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
	guint n = 0;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(stickers); i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);

		if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) != 0)
			n++;
	}
	return n;
}

/* The heading of a pack's emoji, which opens and closes their list. */
static GtkWidget *
list_new(
	EmojiView          *view,
	LatticeStickerPack *pack,
	guint               n,
	gboolean            only
){
	gboolean room = lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM;
	GtkWidget *row = adw_expander_row_new();
	g_autofree gchar *subtitle = g_strdup_printf("%u emoji, %s", n, room ? "for everyone in this room"
	                                                                    : "for you in every room");
	g_autofree gchar *id = room ? g_strconcat("room\n", lattice_sticker_pack_get_state_key(pack), NULL)
	                            : g_strdup("user");
	gpointer open;

	/* a pack's name is a stranger's */
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), room ? lattice_sticker_pack_get_display_name(pack)
	                                                             : "Your emoji");
	adw_expander_row_set_subtitle(ADW_EXPANDER_ROW(row), subtitle);
	if (!g_hash_table_lookup_extended(view->open, id, NULL, &open))
		open = GINT_TO_POINTER(only);
	adw_expander_row_set_expanded(ADW_EXPANDER_ROW(row), GPOINTER_TO_INT(open));
	g_object_set_data_full(G_OBJECT(row), "lattice-pack", g_steal_pointer(&id), g_free);
	g_signal_connect(row, "notify::expanded", G_CALLBACK(on_list_toggled), view);
	return row;
}

/* ── the user's emoji and the room's ─────────────────────────────────── */

/* ":cat:, :dog: and 3 more" */
static gchar *
names_text(
	gchar **names
){
	GString *text = g_string_new(NULL);
	guint n = g_strv_length(names);
	guint shown = n > NAMES_MAX + 1 ? NAMES_MAX : n;
	guint i;

	for (i = 0; i < shown; i++)
		g_string_append_printf(text, "%s:%s:", i == 0 ? "" : i + 1 == n ? " and " : ", ", names[i]);
	if (shown < n)
		g_string_append_printf(text, " and %u more", n - shown);
	return g_string_free(text, FALSE);
}

/* The dialog is busy with the user's and the room's emoji, or no more. */
static void
set_working(
	EmojiView   *view,
	gboolean     working,
	const gchar *text
){
	view->busy = working;
	if (!working)
	{
		view->comparing = FALSE;
		gtk_widget_set_visible(view->progress, FALSE);
	}
	say(view, text);
	update_add(view);
}

/* A question with one thing to do, answered to @callback; it carries
 * @names. */
static void
ask_names(
	EmojiView    *view,
	const gchar  *title,
	const gchar  *body,
	const gchar  *label,
	gboolean      destructive,
	gchar       **names,
	GCallback     callback
){
	AdwDialog *question = adw_alert_dialog_new(title, body);

	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(question), "cancel", "Cancel", "do", label, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(question), "do",
	                                         destructive ? ADW_RESPONSE_DESTRUCTIVE : ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(question), "cancel");
	g_object_set_data_full(G_OBJECT(question), "lattice-names", names, (GDestroyNotify)g_strfreev);
	g_signal_connect_object(question, "response", callback, view->dialog, 0);
	g_set_weak_pointer(&view->question, question);
	adw_dialog_present(question, view->backend->window);
}

static void
on_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error);

	if (view != NULL)
		set_working(view, FALSE, ok ? "Everyone in this room can use your emoji now." : error->message);
}

static void
on_share_response(
	AdwAlertDialog *question,
	const gchar    *response,
	gpointer        user_data
){
	EmojiView *view = view_of(user_data);

	if (view == NULL || view->busy || g_strcmp0(response, "do") != 0)
		return;
	set_working(view, TRUE, "Sharing the emoji\xe2\x80\xa6");
	lattice_account_share_emoji_async(view->account, view->room_id,
	                                  g_object_get_data(G_OBJECT(question), "lattice-names"), NULL, on_shared,
	                                  g_object_ref(view->dialog));
}

static void
on_share_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;
	gchar **names = lattice_account_list_emoji_to_share(view->account, view->room_id);
	g_autofree gchar *list = names_text(names);
	g_autofree gchar *body = NULL;

	(void)button;
	if (names[0] == NULL)
	{
		g_strfreev(names);
		return;
	}
	body = g_strdup_printf("Everyone in this room will be able to use %s. You keep your own.", list);
	ask_names(view, "Share your emoji?", body, "Share", FALSE, names, G_CALLBACK(on_share_response));
}

static void
on_cleaned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error);

	if (view != NULL)
		set_working(view, FALSE, ok ? "Your copies are removed. The room's emoji work in all your rooms."
		                            : error->message);
}

static void
on_clean_response(
	AdwAlertDialog *question,
	const gchar    *response,
	gpointer        user_data
){
	EmojiView *view = view_of(user_data);

	if (view == NULL || view->busy || g_strcmp0(response, "do") != 0)
		return;
	/* they are compared once more before they go */
	view->comparing = TRUE;
	set_working(view, TRUE, "Removing your copies\xe2\x80\xa6");
	lattice_account_remove_doubled_emoji_async(view->account, view->room_id,
	                                           g_object_get_data(G_OBJECT(question), "lattice-names"), NULL,
	                                           on_cleaned, g_object_ref(view->dialog));
}

static void
on_compared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	EmojiView *view = view_of(dialog);
	g_auto(GStrv) same = NULL;
	g_auto(GStrv) different = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *others = NULL;
	g_autofree gchar *list = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *body = NULL;
	gboolean ok = lattice_account_compare_emoji_finish(LATTICE_ACCOUNT(source), result, &same, &different, &error);

	if (view == NULL)
		return;
	if (!ok)
	{
		set_working(view, FALSE, error->message);
		return;
	}
	if (different[0] != NULL)
	{
		g_autofree gchar *text = names_text(different);

		others = g_strdup_printf("Not the same picture as the room's, so they stay: %s.", text);
	}
	if (same[0] == NULL)
	{
		set_working(view, FALSE, others != NULL ? others : "There are no duplicates any more.");
		return;
	}
	set_working(view, FALSE, NULL);
	list = names_text(same);
	title = g_strdup_printf("Remove %u duplicates?", g_strv_length(same));
	body = g_strdup_printf("You and this room both have %s, with the same picture. Yours are removed, and the room's "
	                       "work in all your rooms, for as long as you are in this one. Messages that have them keep "
	                       "them.%s%s", list, others != NULL ? "\n\n" : "", others != NULL ? others : "");
	ask_names(view, title, body, "Remove mine", TRUE, g_steal_pointer(&same), G_CALLBACK(on_clean_response));
}

static void
on_clean_clicked(
	GtkButton *button,
	gpointer   user_data
){
	EmojiView *view = user_data;

	(void)button;
	view->comparing = TRUE;
	gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(view->progress), 0);
	gtk_widget_set_visible(view->progress, TRUE);
	set_working(view, TRUE, "Comparing the pictures\xe2\x80\xa6");
	lattice_account_compare_emoji_async(view->account, view->room_id, NULL, on_compared, g_object_ref(view->dialog));
}

static void
add_action(
	EmojiView   *view,
	GtkWidget   *group,
	const gchar *title,
	const gchar *subtitle,
	const gchar *label,
	GCallback    clicked
){
	GtkWidget *row = adw_action_row_new();
	GtkWidget *button = gtk_button_new_with_label(label);

	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", clicked, view);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
}

/* What there is to do between the user's emoji and the room's. */
static void
add_room_actions(
	EmojiView *view,
	GtkWidget *group
){
	g_auto(GStrv) to_share = lattice_account_list_emoji_to_share(view->account, view->room_id);
	g_auto(GStrv) doubled = lattice_account_list_doubled_emoji(view->account, view->room_id);
	guint n = g_strv_length(to_share);

	if (n > 0)
	{
		g_autofree gchar *text = g_strdup_printf("%u of your emoji %s not in this room yet", n, n == 1 ? "is" : "are");

		add_action(view, group, "Share with this room", text, "Share\xe2\x80\xa6", G_CALLBACK(on_share_clicked));
	}
	n = g_strv_length(doubled);
	if (n > 0)
	{
		g_autofree gchar *text = g_strdup_printf("%u name%s both yours and this room's", n, n == 1 ? " is" : "s are");

		add_action(view, group, "Duplicates", text, "Clean up\xe2\x80\xa6", G_CALLBACK(on_clean_clicked));
	}
}

static void
fill_lists(
	EmojiView *view
){
	g_autoptr(GListModel) packs = NULL;
	GtkWidget *group;
	GtkWidget *child;
	guint n_lists = 0;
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

		if (count_emoji(pack) > 0)
			n_lists++;
	}
	if (n_lists == 0)
		return;
	group = adw_preferences_group_new();
	gtk_box_append(GTK_BOX(view->lists), group);
	add_room_actions(view, group);
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
		gboolean room = lattice_sticker_pack_get_source(pack) == LATTICE_STICKER_PACK_SOURCE_ROOM;
		guint n = count_emoji(pack);
		guint shown = 0;
		GtkWidget *list;

		if (n == 0)
			continue;
		list = list_new(view, pack, n, n_lists == 1);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), list);
		for (k = 0; k < g_list_model_get_n_items(stickers) && shown < ROWS_MAX; k++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);
			const gchar *shortcode = lattice_sticker_get_shortcode(sticker);
			g_autofree gchar *title = NULL;
			GtkWidget *row;
			GtkWidget *remove;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0)
				continue;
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
			adw_expander_row_add_row(ADW_EXPANDER_ROW(list), row);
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

	if (view == NULL)
		return;
	fill_lists(view);
	update_add(view);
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

/* Opens the dialog; NULL without a signed-in account. */
static EmojiView *
emoji_dialog(
	LatticeGtkChat *chat
){
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);
	EmojiView *view;
	GtkWidget *toolbar;
	GtkWidget *box;
	GtkWidget *group;
	GtkWidget *row;
	GtkWidget *leave_out;

	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		lattice_gtk_toast(chat->backend, "Custom emoji need a signed-in account");
		return NULL;
	}
	view = g_new0(EmojiView, 1);
	view->backend = g_object_ref(chat->backend);
	view->account = g_object_ref(account);
	view->room_id = g_strdup(chat->room_id);
	view->chosen = g_ptr_array_new_with_free_func(chosen_free);
	view->open = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Custom emoji");
	adw_dialog_set_content_width(view->dialog, 460);
	g_object_set_data_full(G_OBJECT(view->dialog), VIEW_KEY, view, view_free);

	group = view->add_group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Add emoji");
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Pictures");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "PNG, JPEG, GIF or WebP, one or several; square ones look best");
	view->choose = gtk_button_new_with_label("Choose\xe2\x80\xa6");
	gtk_widget_set_valign(view->choose, GTK_ALIGN_CENTER);
	g_signal_connect(view->choose, "clicked", G_CALLBACK(on_choose_clicked), view);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), view->choose);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 18);
	gtk_box_append(GTK_BOX(box), group);
	view->names = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(view->names), "Names");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(view->names), "Letters, digits, - _ + and .");
	gtk_box_append(GTK_BOX(box), view->names);
	view->taken = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	view->taken_text = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(view->taken_text), TRUE);
	gtk_box_append(GTK_BOX(view->taken), view->taken_text);
	leave_out = gtk_button_new_with_label("Leave them out");
	gtk_widget_set_halign(leave_out, GTK_ALIGN_CENTER);
	g_signal_connect(leave_out, "clicked", G_CALLBACK(on_leave_out_clicked), view);
	gtk_box_append(GTK_BOX(view->taken), leave_out);
	gtk_box_append(GTK_BOX(box), view->taken);
	view->progress = gtk_progress_bar_new();
	gtk_widget_set_visible(view->progress, FALSE);
	gtk_box_append(GTK_BOX(box), view->progress);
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
	fill_lists(view);
	update_add(view);
	g_signal_connect_object(account, "emoji-progress", G_CALLBACK(on_progress), view->dialog, 0);
	g_signal_connect_object(lattice_account_get_emote_packs(account, view->room_id), "items-changed",
	                        G_CALLBACK(on_packs_changed), view->dialog, G_CONNECT_SWAPPED);
	g_signal_connect(view->dialog, "closed", G_CALLBACK(on_closed), view);
	adw_dialog_present(view->dialog, chat->backend->window);
	return view;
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
	(void)emoji_dialog(chat);
}

/* ── beside the emoji chooser ────────────────────────────────────────── */

static void
on_strip_clicked(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	g_autoptr(GtkWidget) chooser = popover != NULL ? g_object_ref(popover) : NULL;
	g_autoptr(LatticeSticker) emoji = g_object_ref(g_object_get_data(G_OBJECT(button), "lattice-emoji"));
	Strip *strip;

	if (chooser == NULL)
		return;
	gtk_popover_popdown(GTK_POPOVER(chooser));
	strip = g_object_get_data(G_OBJECT(chooser), STRIP_KEY);
	strip->picked(user_data, chooser, emoji);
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

/*
 * share_height:
 *
 * Half of the chooser for the custom emoji, or what they need when that is
 * less; the rest for its own, so the chooser stays as tall as it was.
 */
static void
share_height(
	Strip *strip
){
	gint width;
	gint height = 0;

	if (strip->stock == NULL)
		return;
	gtk_widget_measure(strip->own, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
	if (gtk_widget_get_first_child(strip->box) != NULL)
		gtk_widget_measure(strip->box, GTK_ORIENTATION_VERTICAL, width, NULL, &height, NULL, NULL);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(strip->stock),
	                                           2 * HALF_HEIGHT - MIN(height, HALF_HEIGHT));
}

/* The custom emoji whose names have what is searched for (all when nothing
 * is): GTK's search knows its own only. */
static void
fill_strip(
	LatticeGtkChat *chat,
	Strip          *strip
){
	const gchar *query = strip->search != NULL ? gtk_editable_get_text(GTK_EDITABLE(strip->search)) : "";
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(GListModel) found = NULL;
	GtkWidget *child;
	guint shown = 0;
	guint i;

	while ((child = gtk_widget_get_first_child(strip->box)) != NULL)
		adw_wrap_box_remove(ADW_WRAP_BOX(strip->box), child);
	if (chat->room_id != NULL)
		packs = lattice_app_get_sticker_packs(chat->backend->app, chat->room_id, LATTICE_STICKER_USAGE_EMOTICON);
	if (packs != NULL)
		found = lattice_sticker_packs_search(packs, query, LATTICE_STICKER_USAGE_EMOTICON, STRIP_SEARCH_MAX);
	for (i = 0; found != NULL && i < g_list_model_get_n_items(found) && shown < STRIP_MAX; i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(found, i);
		g_autofree gchar *name = NULL;
		GtkWidget *item;

		/* only one the server has can be in a message or a reaction */
		if (lattice_sticker_get_url(sticker) == NULL)
			continue;
		name = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker));
		item = gtk_button_new();
		gtk_button_set_child(GTK_BUTTON(item), lattice_gtk_stickers_thumbnail(chat->backend,
		                                                                     lattice_sticker_get_url(sticker), THUMB_SIZE));
		gtk_widget_add_css_class(item, "flat");
		gtk_widget_set_tooltip_text(item, name);
		gtk_accessible_update_property(GTK_ACCESSIBLE(item), GTK_ACCESSIBLE_PROPERTY_LABEL, name, -1);
		g_object_set_data_full(G_OBJECT(item), "lattice-emoji", g_object_ref(sticker), g_object_unref);
		g_signal_connect(item, "clicked", G_CALLBACK(on_strip_clicked), chat);
		adw_wrap_box_append(ADW_WRAP_BOX(strip->box), item);
		shown++;
	}
	gtk_widget_set_visible(gtk_widget_get_ancestor(strip->box, GTK_TYPE_SCROLLED_WINDOW), shown > 0);
	share_height(strip);
}

/* The chooser opens: the packs may have changed since, and the room. */
static void
on_chooser_shown(
	GtkWidget *chooser,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	Strip *strip = g_object_get_data(G_OBJECT(chooser), STRIP_KEY);
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);

	fill_strip(chat, strip);
	gtk_widget_set_visible(strip->add, account != NULL && lattice_account_get_signed_in(account));
}

static void
on_search_changed(
	GtkEditable *search,
	gpointer     user_data
){
	GtkWidget *chooser = gtk_widget_get_ancestor(GTK_WIDGET(search), GTK_TYPE_EMOJI_CHOOSER);

	if (chooser != NULL && gtk_widget_get_visible(chooser))
		fill_strip(user_data, g_object_get_data(G_OBJECT(chooser), STRIP_KEY));
}

/* The search field somewhere in @widget, or NULL. */
static GtkWidget *
find_search(
	GtkWidget *widget
){
	GtkWidget *child;

	if (GTK_IS_EDITABLE(widget))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_search(child);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/* The first scrolled window in @widget, or NULL. */
static GtkWidget *
find_scroller(
	GtkWidget *widget
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (GTK_IS_SCROLLED_WINDOW(widget))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL;
	     child = gtk_widget_get_next_sibling(child))
		found = find_scroller(child);
	return found;
}

/*
 * lattice_gtk_emoji_extend_chooser:
 *
 * Puts the room's custom emoji and "Add emoji" under @chooser's own;
 * @picked is told which of them was clicked, after @chooser closed.
 */
void
lattice_gtk_emoji_extend_chooser(
	LatticeGtkChat        *chat,
	GtkWidget             *chooser,
	LatticeGtkEmojiPicked  picked
){
	GtkWidget *own = gtk_popover_get_child(GTK_POPOVER(chooser));
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *button;
	Strip *strip;

	if (own == NULL)
		return;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	strip = g_new0(Strip, 1);
	strip->picked = picked;
	/* lines that scroll up and down, as the chooser's own do */
	strip->box = lattice_gtk_wrap_row_new(0);
	adw_wrap_box_set_align(ADW_WRAP_BOX(strip->box), 0.0f);
	gtk_widget_set_valign(strip->box, GTK_ALIGN_START);
	strip->search = find_search(own);
	strip->own = own;
	strip->stock = find_scroller(own);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), HALF_HEIGHT);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), strip->box);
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
	strip->add = button;
	g_object_set_data_full(G_OBJECT(chooser), STRIP_KEY, strip, g_free);
	if (strip->search != NULL)
		g_signal_connect(strip->search, "changed", G_CALLBACK(on_search_changed), chat);
	g_signal_connect(chooser, "show", G_CALLBACK(on_chooser_shown), chat);
}

/* ── make gui-smoke ──────────────────────────────────────────────────── */

/* How the chooser's height is shared, once it is laid out. */
static gboolean
chooser_smoke_report(
	gpointer user_data
){
	GWeakRef *ref = user_data;
	g_autoptr(GtkWidget) chooser = g_weak_ref_get(ref);
	Strip *strip = chooser != NULL ? g_object_get_data(G_OBJECT(chooser), STRIP_KEY) : NULL;

	if (strip != NULL && strip->stock != NULL && gtk_widget_get_mapped(chooser))
	{
		gint own = gtk_widget_get_height(strip->stock);
		gint custom = gtk_widget_get_height(gtk_widget_get_ancestor(strip->box, GTK_TYPE_SCROLLED_WINDOW));

		g_print("gui-smoke: emoji chooser: its own %d px, custom %d px: %s\n", own, custom,
		        custom > 0 && custom >= own - 1 ? "half at least" : "too little");
	}
	g_weak_ref_clear(ref);
	g_free(ref);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_emoji_chooser_smoke:
 *
 * make gui-smoke: @n more custom emoji (without a picture) in the open
 * @chooser, and how its height is shared then.
 */
void
lattice_gtk_emoji_chooser_smoke(
	GtkWidget *chooser,
	guint      n
){
	Strip *strip = g_object_get_data(G_OBJECT(chooser), STRIP_KEY);
	GtkWidget *child = strip != NULL ? gtk_widget_get_first_child(strip->box) : NULL;
	GWeakRef *ref;
	guint i;

	if (child == NULL)
		return;
	for (i = 0; i < n; i++)
	{
		GtkWidget *item = gtk_button_new();

		gtk_button_set_child(GTK_BUTTON(item), lattice_gtk_stickers_thumbnail(NULL, NULL, THUMB_SIZE));
		adw_wrap_box_append(ADW_WRAP_BOX(strip->box), item);
	}
	share_height(strip);
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, chooser);
	g_timeout_add(150, chooser_smoke_report, ref);
}

#define EMOJI_SMOKE_WAIT_US (15 * G_USEC_PER_SEC)

typedef struct
{
	LatticeGtkBackend *self;
	AdwDialog         *dialog;      /* ref */
	GSourceFunc        next;
	guint              step;
	gint64             until;
} EmojiSmoke;

/* The button called @label under @widget, or NULL. */
static GtkWidget *
smoke_button(
	GtkWidget   *widget,
	const gchar *label
){
	GtkWidget *child;

	if (GTK_IS_BUTTON(widget) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), label) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = smoke_button(child, label);

		if (found != NULL)
			return found;
	}
	return NULL;
}

static gboolean
emoji_smoke_step(
	gpointer user_data
){
	static const gchar *const labels[] = { "Share\xe2\x80\xa6", "Share", "Clean up\xe2\x80\xa6", "Remove mine" };
	EmojiSmoke *s = user_data;
	EmojiView *view = view_of(s->dialog);
	const gchar *stop = g_getenv("LATTICE_GUI_SMOKE_EMOJI");
	GtkWidget *button = NULL;

	/* a button in the dialog, the one in its question, and so on */
	if (view != NULL && !view->busy && s->step < G_N_ELEMENTS(labels) && (s->step % 2 == 0 || view->question != NULL))
		button = smoke_button(s->step % 2 == 0 ? view->lists : GTK_WIDGET(view->question), labels[s->step]);
	if (view != NULL && s->step == G_N_ELEMENTS(labels) && !view->busy)
	{
		g_auto(GStrv) doubled = lattice_account_list_doubled_emoji(view->account, view->room_id);
		g_auto(GStrv) to_share = lattice_account_list_emoji_to_share(view->account, view->room_id);

		if ((g_strv_length(doubled) != 1 || to_share[0] != NULL) && g_get_monotonic_time() < s->until)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: emoji: in the end: %u to share, %u doubled, \"%s\"\n", g_strv_length(to_share),
		        g_strv_length(doubled), gtk_label_get_text(GTK_LABEL(view->status)));
	}
	else if (view != NULL && s->step < G_N_ELEMENTS(labels))
	{
		if (button == NULL && g_get_monotonic_time() < s->until)
			return G_SOURCE_CONTINUE;
		if (s->step == 0)
			g_print("gui-smoke: emoji: %s\n",
			        adw_preferences_group_get_description(ADW_PREFERENCES_GROUP(view->add_group)));
		if (s->step % 2 == 1 && view->question != NULL)
			g_print("gui-smoke: emoji: asks: %s %s\n",
			        adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(view->question)),
			        adw_alert_dialog_get_body(ADW_ALERT_DIALOG(view->question)));
		g_print("gui-smoke: emoji: \"%s\": %s\n", labels[s->step], button != NULL ? "pressed" : "NOT there");
		/* a number: a picture of what is there at that step */
		if (button != NULL && (stop == NULL || g_ascii_strtoull(stop, NULL, 10) != s->step + 2))
		{
			g_signal_emit_by_name(button, "clicked");
			s->step++;
			s->until = g_get_monotonic_time() + EMOJI_SMOKE_WAIT_US;
			return G_SOURCE_CONTINUE;
		}
	}
	else if (view != NULL && g_get_monotonic_time() < s->until)
		return G_SOURCE_CONTINUE;
	g_timeout_add(600, s->next, s->self);
	g_object_unref(s->dialog);
	g_free(s);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_emoji_smoke:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_EMOJI=1, signed in to a mock with
 * --emoji): the user's emoji are shared with the room, then their copies
 * of what it has are removed, by the dialog's buttons.  2 to 5 instead of
 * 1 stops at that step, for a picture of it.
 */
void
lattice_gtk_emoji_smoke(
	LatticeGtkBackend *self,
	GSourceFunc        next
){
	EmojiSmoke *s = g_new0(EmojiSmoke, 1);
	EmojiView *view;

	s->self = self;
	s->next = next;
	s->until = g_get_monotonic_time() + EMOJI_SMOKE_WAIT_US;
	view = emoji_dialog(self->chat);
	if (view == NULL)
	{
		g_print("gui-smoke: emoji: no dialog\n");
		g_free(s);
		g_timeout_add(400, next, self);
		return;
	}
	s->dialog = g_object_ref(view->dialog);
	g_timeout_add(200, emoji_smoke_step, s);
}
