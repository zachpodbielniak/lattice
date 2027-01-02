/* lattice-gtk-share.c - what another app shares with lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Android's share sheet hands lattice a text, a link or files, and maybe
 * the room the user picked there.  They go into that room's composer, or a
 * dialog asks for the room.  Nothing is sent: the user looks at it, adds
 * what they want and presses send, as with anything else they write.
 *
 * A share waits while lattice is locked, while the accounts and drafts are
 * being read and until the rooms are listed; it may well be what started
 * lattice.  Any app can share, and name any room: a room is only ever a
 * suggestion, looked up in the user's own list.
 *
 * The other way round, lattice gives Android the rooms the user wrote in
 * last (ui.share_rooms), which the share sheet shows beside the apps.
 *
 * Where nothing shares (every other system) only make gui-smoke comes here.
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__
#include <libredroid-share.h>
#endif

/* what Android shows at most; the launcher's menu has room for fewer */
#define SHARE_TARGETS     (8)
/* the rooms change with every message: they are looked at this long after */
#define SHARE_SETTLE_MS   (3000)
#define SHARE_PICTURE     (96)
/* Android puts the keyboard back a moment after its window has the focus
 * again, and only then does it go away when asked to */
#ifdef __ANDROID__
#define SHARE_LOOK_MS     (350)
#else
#define SHARE_LOOK_MS     (0)
#endif

/* something shared, until it is in a composer */
typedef struct
{
	gchar  *target;    /* "account room" of ours, or whatever the other app said */
	gchar  *subject;
	gchar  *text;
	gchar **files;     /* in a directory the backend keeps */
} Share;

struct _LatticeGtkShares
{
	LatticeGtkBackend    *backend;
	GQueue                waiting;      /* Share */
	LatticeRoomListModel *rooms;        /* watched */
	LatticeDraftStore    *drafts;       /* watched */
	GCancellable         *cancel;
	guint                 idle_id;
	AdwDialog            *picker;       /* weak: the question for the room */
#ifdef __ANDROID__
	guint                 publish_id;
	GCancellable         *publish_cancel;
	gchar                *published;    /* what Android has; NULL when unknown */
#endif
};

static void look_later(LatticeGtkShares *shares);

static void
share_free(
	gpointer data
){
	Share *share = data;

	if (share == NULL)
		return;
	g_free(share->target);
	g_free(share->subject);
	g_free(share->text);
	g_strfreev(share->files);
	g_free(share);
}

static gboolean
share_is_empty(
	Share *share
){
	return share->text == NULL && share->subject == NULL && (share->files == NULL || share->files[0] == NULL);
}

/* ── into the composer ───────────────────────────────────────────────── */

/* Puts @share into @room_id's composer. */
static void
share_place(
	LatticeGtkShares *shares,
	Share            *share,
	const gchar      *account_id,
	const gchar      *room_id
){
	LatticeGtkBackend *self = shares->backend;
	LatticeGtkChat *chat;
	guint i;

	lattice_gtk_show_room(self, account_id, room_id);
	chat = self->chat;
	if (chat == NULL || chat->controller == NULL || g_strcmp0(chat->room_id, room_id) != 0)
	{
		lattice_gtk_toast(self, "The room could not be opened: nothing was shared");
		return;
	}
	if (share_is_empty(share))
		return;
	/* an edit is of another message: it is left, and the draft comes back */
	if (lattice_chat_controller_get_editing(chat->controller) != NULL)
		lattice_chat_controller_cancel(chat->controller);
	lattice_gtk_composer_add_shared(chat, share->subject, share->text);
	for (i = 0; share->files != NULL && share->files[i] != NULL; i++)
		lattice_gtk_composer_attach_path(chat, share->files[i]);
}

/* ── which room ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkShares *shares;
	Share            *share;    /* NULL once it was placed */
	gchar            *account;
	GtkWidget        *search;
	GtkWidget        *list;
	AdwDialog        *dialog;
} Picker;

static void
picker_free(
	gpointer data
){
	Picker *p = data;

	share_free(p->share);
	g_free(p->account);
	g_free(p);
}

/* The dialog went without a room.  Because lattice was locked: the share
 * waits, and it asks again.  Otherwise the user does not want to. */
static void
on_picker_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	Picker *p = user_data;
	LatticeGtkShares *shares = p->shares;

	(void)dialog;
	if (p->share != NULL && lattice_gtk_is_locked(shares->backend))
		g_queue_push_head(&shares->waiting, g_steal_pointer(&p->share));
	g_clear_weak_pointer(&shares->picker);
	look_later(shares);
}

static void
on_picker_row(
	GtkListBox    *list,
	GtkListBoxRow *row,
	gpointer       user_data
){
	Picker *p = user_data;
	Share *share = g_steal_pointer(&p->share);
	LatticeGtkShares *shares = p->shares;
	g_autofree gchar *room_id = g_strdup(g_object_get_data(G_OBJECT(row), "lattice-room"));
	g_autofree gchar *account = g_strdup(p->account);

	(void)list;
	if (share == NULL)
		return;
	/* first the dialog: the keyboard goes to the composer after it */
	adw_dialog_force_close(p->dialog);
	share_place(shares, share, account, room_id);
	share_free(share);
}

static gboolean
picker_filter(
	GtkListBoxRow *row,
	gpointer       user_data
){
	Picker *p = user_data;
	g_autofree gchar *needle = g_utf8_casefold(gtk_editable_get_text(GTK_EDITABLE(p->search)), -1);
	g_autofree gchar *name = g_utf8_casefold(g_object_get_data(G_OBJECT(row), "lattice-name"), -1);

	return strstr(name, needle) != NULL;
}

static void
on_picker_search(
	GtkSearchEntry *search,
	gpointer        user_data
){
	Picker *p = user_data;

	(void)search;
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(p->list));
}

/* Return in the search: the first room it left. */
static void
on_picker_activate(
	GtkSearchEntry *search,
	gpointer        user_data
){
	Picker *p = user_data;
	GtkWidget *row;

	/* ::search-changed comes a moment after the typing: without this a
	 * quick Return takes the first room of the list as it was before */
	on_picker_search(search, p);
	for (row = gtk_widget_get_first_child(p->list); row != NULL; row = gtk_widget_get_next_sibling(row))
	{
		if (GTK_IS_LIST_BOX_ROW(row) && gtk_widget_get_child_visible(row))
		{
			on_picker_row(GTK_LIST_BOX(p->list), GTK_LIST_BOX_ROW(row), p);
			return;
		}
	}
}

/* What is shared, in a line over the rooms. */
static gchar *
share_describe(
	Share *share
){
	guint files = share->files != NULL ? g_strv_length(share->files) : 0;
	g_autofree gchar *line = NULL;

	if (files == 1)
		return g_filename_display_basename(share->files[0]);
	if (files > 1)
		return g_strdup_printf("%u files", files);
	line = g_utf8_make_valid(share->text != NULL ? share->text : share->subject, -1);
	g_strstrip(line);
	g_strdelimit(line, "\r\n\t", ' ');
	return g_steal_pointer(&line);
}

static GtkWidget *
picker_row(
	LatticeGtkBackend   *self,
	LatticeRoomListItem *room
){
	const gchar *name = lattice_room_list_item_get_name(room);
	const gchar *room_id = lattice_room_list_item_get_room_id(room);
	GtkWidget *row = adw_action_row_new();
	GtkWidget *avatar;

	if (name == NULL || *name == '\0')
		name = room_id;
	avatar = adw_avatar_new(LATTICE_GTK_AVATAR, name, TRUE);
	lattice_gtk_media_load_avatar(self, avatar, lattice_room_list_item_get_avatar_mxc(room));
	adw_action_row_add_prefix(ADW_ACTION_ROW(row), avatar);
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
	adw_action_row_set_title_lines(ADW_ACTION_ROW(row), 1);
	if ((lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name("channel-secure-symbolic"));
	gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
	g_object_set_data_full(G_OBJECT(row), "lattice-room", g_strdup(room_id), g_free);
	g_object_set_data_full(G_OBJECT(row), "lattice-name", g_strdup(name), g_free);
	return row;
}

static void
on_picker_rooms(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GWeakRef *ref = user_data;
	g_autoptr(GObject) dialog = g_weak_ref_get(ref);
	g_autoptr(GListModel) rooms = NULL;
	Picker *p;
	guint i;

	rooms = lattice_app_list_share_rooms_finish(LATTICE_APP(source), result, NULL);
	g_weak_ref_clear(ref);
	g_free(ref);
	if (rooms == NULL || dialog == NULL)
		return;
	p = g_object_get_data(dialog, "lattice-share");
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);

		gtk_list_box_append(GTK_LIST_BOX(p->list), picker_row(p->shares->backend, room));
	}
	/* on a phone the rooms first: its keyboard would cover them */
	gtk_widget_grab_focus(lattice_gtk_is_touch() ? p->list : p->search);
}

/* Asks for the room @share goes to, those written in last on top. */
static void
picker_show(
	LatticeGtkShares *shares,
	Share            *share
){
	LatticeGtkBackend *self = shares->backend;
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	g_autofree gchar *what = share_describe(share);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *label = gtk_label_new(what);
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *view = adw_toolbar_view_new();
	GWeakRef *ref = g_new0(GWeakRef, 1);
	Picker *p = g_new0(Picker, 1);

	p->shares = shares;
	p->share = share;
	p->account = g_strdup(account != NULL ? lattice_account_get_user_id(account) : NULL);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "dim-label");
	gtk_box_append(GTK_BOX(box), label);
	p->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(p->search), "Search rooms");
	gtk_box_append(GTK_BOX(box), p->search);
	p->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->list), GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(p->list), TRUE);
	gtk_list_box_set_filter_func(GTK_LIST_BOX(p->list), picker_filter, p, NULL);
	gtk_widget_add_css_class(p->list, "boxed-list");
	gtk_widget_set_valign(p->list, GTK_ALIGN_START);
	g_signal_connect(p->list, "row-activated", G_CALLBACK(on_picker_row), p);
	g_signal_connect(p->search, "search-changed", G_CALLBACK(on_picker_search), p);
	g_signal_connect(p->search, "activate", G_CALLBACK(on_picker_activate), p);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), p->list);
	gtk_widget_set_vexpand(scroller, TRUE);
	gtk_box_append(GTK_BOX(box), scroller);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), box);
	p->dialog = adw_dialog_new();
	adw_dialog_set_title(p->dialog, "Share to\xe2\x80\xa6");
	adw_dialog_set_content_width(p->dialog, 420);
	adw_dialog_set_content_height(p->dialog, 560);
	adw_dialog_set_child(p->dialog, view);
	g_object_set_data_full(G_OBJECT(p->dialog), "lattice-share", p, picker_free);
	g_signal_connect(p->dialog, "closed", G_CALLBACK(on_picker_closed), p);
	g_set_weak_pointer(&shares->picker, p->dialog);
	/* the composer had the keyboard: on a phone it would cover the rooms */
	if (lattice_gtk_is_touch())
		gtk_window_set_focus(GTK_WINDOW(self->window), NULL);
	adw_dialog_present(p->dialog, self->window);
	g_weak_ref_init(ref, p->dialog);
	lattice_app_list_share_rooms_async(self->app, 0, shares->cancel, on_picker_rooms, ref);
}

/* ── when ────────────────────────────────────────────────────────────── */

/* The room @share names: one of an account that is signed in, else FALSE. */
static gboolean
share_find_target(
	LatticeGtkShares  *shares,
	Share             *share,
	gchar            **account_id,
	gchar            **room_id
){
	LatticeGtkBackend *self = shares->backend;
	g_auto(GStrv) parts = NULL;
	GListModel *accounts;
	guint i;

	if (share->target == NULL)
		return FALSE;
	parts = g_strsplit(share->target, " ", 2);
	if (parts[0] == NULL || parts[1] == NULL)
		return FALSE;
	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeRoomListModel *rooms;
		LatticeRoomListItem *room;

		if (g_strcmp0(lattice_account_get_user_id(account), parts[0]) != 0)
			continue;
		rooms = lattice_account_get_rooms(account);
		room = rooms != NULL ? lattice_room_list_model_lookup(rooms, parts[1]) : NULL;
		if (room == NULL || (lattice_room_list_item_get_flags(room) &
		                     (LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SMART_FOLDER)) != 0)
			return FALSE;
		*account_id = g_strdup(parts[0]);
		*room_id = g_strdup(parts[1]);
		return TRUE;
	}
	return FALSE;
}

/* Hands on what waits, once everything it needs is there. */
static void
look(
	LatticeGtkShares *shares
){
	LatticeGtkBackend *self = shares->backend;
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	LatticeDraftStore *drafts = lattice_app_get_drafts(self->app);

	if (g_queue_is_empty(&shares->waiting) || shares->picker != NULL || self->window == NULL || self->chat == NULL ||
	    self->accounts_loading || lattice_gtk_is_locked(self))
		return;
#ifdef __ANDROID__
	/* the other app, or the share sheet, is still in front */
	if (!lattice_gtk_window_in_front(self->window))
		return;
#endif
	/* the text goes after the draft, which is then the draft */
	if (!lattice_draft_store_get_loaded(drafts))
	{
		if (shares->drafts == NULL)
		{
			shares->drafts = g_object_ref(drafts);
			g_signal_connect_swapped(drafts, "notify::loaded", G_CALLBACK(look_later), shares);
		}
		return;
	}
	/* signed out, or the rooms are still to come: on_rooms_changed() and
	 * the list itself say when */
	if (rooms == NULL || g_list_model_get_n_items(G_LIST_MODEL(rooms)) == 0)
		return;
	while (!g_queue_is_empty(&shares->waiting))
	{
		Share *share = g_queue_pop_head(&shares->waiting);
		g_autofree gchar *account_id = NULL;
		g_autofree gchar *room_id = NULL;

		if (share_find_target(shares, share, &account_id, &room_id))
			share_place(shares, share, account_id, room_id);
		else if (!share_is_empty(share))
		{
			picker_show(shares, share);
			return;
		}
		else
			lattice_gtk_toast(self, "That room is not in your list any more");
		share_free(share);
	}
}

static gboolean
on_look(
	gpointer user_data
){
	LatticeGtkShares *shares = user_data;

	shares->idle_id = 0;
	look(shares);
	return G_SOURCE_REMOVE;
}

static void
look_later(
	LatticeGtkShares *shares
){
	if (shares->idle_id == 0 && !g_queue_is_empty(&shares->waiting))
		shares->idle_id = g_timeout_add(SHARE_LOOK_MS, on_look, shares);
}

/*
 * lattice_gtk_share_take:
 * @self: the backend
 * @target: (nullable): the room as the other side names it
 * @subject: (nullable): a title
 * @text: (nullable): the text
 * @directory: (nullable): where @files are; wiped when the frontend closes
 * @files: (nullable) (array zero-terminated=1): paths of copies of the files
 *
 * Something another app shared: into the room's composer as soon as
 * lattice is ready.  With a @target alone the room opens.
 */
void
lattice_gtk_share_take(
	LatticeGtkBackend   *self,
	const gchar         *target,
	const gchar         *subject,
	const gchar         *text,
	const gchar         *directory,
	const gchar * const *files
){
	Share *share;

	if (self->shares == NULL)
		return;
	if (directory != NULL)
		lattice_gtk_keep_pasted_dir(self, g_strdup(directory));
	share = g_new0(Share, 1);
	share->target = g_strdup(target);
	share->subject = g_strdup(subject);
	share->text = g_strdup(text);
	share->files = g_strdupv((gchar **)files);
	if (share->target == NULL && share_is_empty(share))
	{
		share_free(share);
		return;
	}
	g_queue_push_tail(&self->shares->waiting, share);
	look_later(self->shares);
}

/* ── the rooms Android offers ────────────────────────────────────────── */

#ifdef __ANDROID__

typedef struct _ShareRow ShareRow;

/* the rooms on their way to Android, while their pictures are fetched */
typedef struct
{
	LatticeGtkShares *shares;    /* valid unless @cancel is cancelled */
	GCancellable     *cancel;
	ShareRow         *rows;
	guint             n_rows;
	guint             pending;
	gchar            *signature;
} Publish;

struct _ShareRow
{
	Publish *publish;
	gchar   *id;
	gchar   *name;
	GBytes  *picture;
};

static gboolean on_publish(gpointer user_data);

static void
publish_free(
	Publish *p
){
	guint i;

	for (i = 0; i < p->n_rows; i++)
	{
		g_free(p->rows[i].id);
		g_free(p->rows[i].name);
		g_clear_pointer(&p->rows[i].picture, g_bytes_unref);
	}
	g_free(p->rows);
	g_free(p->signature);
	g_object_unref(p->cancel);
	g_free(p);
}

static void
publish_later(
	LatticeGtkShares *shares
){
	if (shares->publish_id == 0)
		shares->publish_id = g_timeout_add(SHARE_SETTLE_MS, on_publish, shares);
}

/* All pictures are there, or failed: gives the rows to Android. */
static void
publish_done(
	Publish *p
){
	LatticeGtkShares *shares = p->shares;
	g_autofree LibredroidShareTarget *targets = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	if (--p->pending > 0)
		return;
	if (!g_cancellable_is_cancelled(p->cancel) && shares->backend->window != NULL)
	{
		targets = g_new0(LibredroidShareTarget, p->n_rows + 1);
		for (i = 0; i < p->n_rows; i++)
		{
			targets[i].id = p->rows[i].id;
			targets[i].name = p->rows[i].name;
			targets[i].picture = p->rows[i].picture;
		}
		if (libredroid_share_set_targets(GTK_WINDOW(shares->backend->window), targets, p->n_rows, &error))
		{
			g_free(shares->published);
			shares->published = g_strdup(p->signature);
		}
		else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED))
			publish_later(shares);
		else
			g_warning("share: Android did not take the rooms: %s", error->message);
	}
	publish_free(p);
}

static void
on_publish_picture(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ShareRow *row = user_data;

	/* without one Android's side draws a letter */
	row->picture = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, NULL);
	publish_done(row->publish);
}

static void
publish_rooms(
	LatticeGtkShares *shares,
	GListModel       *rooms
){
	LatticeApp *app = shares->backend->app;
	LatticeAccount *account = lattice_app_get_active_account(app);
	GString *signature = g_string_new(NULL);
	guint n = rooms != NULL && account != NULL ? g_list_model_get_n_items(rooms) : 0;
	Publish *p = g_new0(Publish, 1);
	guint i;

	p->shares = shares;
	p->cancel = g_object_ref(shares->publish_cancel);
	p->rows = g_new0(ShareRow, n + 1);
	p->n_rows = n;
	p->pending = 1;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);
		const gchar *name = lattice_room_list_item_get_name(room);
		const gchar *mxc = lattice_room_list_item_get_avatar_mxc(room);

		p->rows[i].publish = p;
		p->rows[i].id = g_strdup_printf("%s %s", lattice_account_get_user_id(account),
		                                lattice_room_list_item_get_room_id(room));
		p->rows[i].name = g_strdup(name != NULL && *name != '\0' ? name : lattice_room_list_item_get_room_id(room));
		g_string_append_printf(signature, "%s\n%s\n%s\n", p->rows[i].id, p->rows[i].name, mxc != NULL ? mxc : "");
	}
	p->signature = g_string_free(signature, FALSE);
	if (g_strcmp0(p->signature, shares->published) == 0)
	{
		publish_free(p);
		return;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);
		const gchar *mxc = lattice_room_list_item_get_avatar_mxc(room);

		if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://"))
			continue;
		p->pending++;
		lattice_app_download_media_async(app, mxc, SHARE_PICTURE, SHARE_PICTURE, p->cancel, on_publish_picture,
		                                 &p->rows[i]);
	}
	publish_done(p);
}

static void
on_publish_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GListModel) rooms = lattice_app_list_share_rooms_finish(LATTICE_APP(source), result, NULL);

	/* NULL: cancelled, and @user_data may be gone */
	if (rooms != NULL && g_list_model_get_n_items(rooms) > 0)
		publish_rooms(user_data, rooms);
}

static gboolean
on_publish(
	gpointer user_data
){
	LatticeGtkShares *shares = user_data;
	LatticeGtkBackend *self = shares->backend;
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));

	shares->publish_id = 0;
	/* nothing is known of the accounts yet: what Android has stays.  The
	 * demo's rooms are not the user's: they are not offered */
	if (self->accounts_loading || self->window == NULL)
		return G_SOURCE_REMOVE;
	g_cancellable_cancel(shares->publish_cancel);
	g_object_unref(shares->publish_cancel);
	shares->publish_cancel = g_cancellable_new();
	if (!lattice_config_get_boolean(lattice_app_get_config(self->app), "ui.share_rooms") ||
	    lattice_app_get_demo(self->app) || g_list_model_get_n_items(accounts) == 0)
		publish_rooms(shares, NULL);
	else
		lattice_app_list_share_rooms_async(self->app, SHARE_TARGETS, shares->publish_cancel, on_publish_listed, shares);
	return G_SOURCE_REMOVE;
}

/* The option, or the account: at once, not when the rooms have settled. */
static void
publish_now(
	LatticeGtkShares *shares
){
	g_clear_handle_id(&shares->publish_id, g_source_remove);
	on_publish(shares);
}

static void
on_shared(
	const LibredroidShare *share,
	gpointer               user_data
){
	LatticeGtkBackend *self = user_data;

	if (share->problem != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Not everything could be shared: %s", share->problem);

		lattice_gtk_toast(self, text);
	}
	lattice_gtk_share_take(self, share->target, share->subject, share->text, share->directory, share->files);
}

#endif /* __ANDROID__ */

#ifdef __ANDROID__
/* lattice is in front again, or no more */
static void
on_front(
	GObject    *surface,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self = user_data;

	(void)surface;
	(void)pspec;
	if (self->shares != NULL)
		look_later(self->shares);
}
#endif

/* ── the backend's side ──────────────────────────────────────────────── */

static void
on_room_items(
	LatticeGtkShares *shares
){
	look_later(shares);
#ifdef __ANDROID__
	publish_later(shares);
#endif
}

/*
 * lattice_gtk_share_follow:
 *
 * The rooms are another account's, the accounts were read, or lattice was
 * unlocked: a share that waits may go on.
 */
void
lattice_gtk_share_follow(
	LatticeGtkBackend *self
){
	LatticeGtkShares *shares = self->shares;
	LatticeRoomListModel *rooms;

	if (shares == NULL)
		return;
	rooms = lattice_app_get_rooms(self->app);
	if (rooms != shares->rooms)
	{
		if (shares->rooms != NULL)
			g_signal_handlers_disconnect_by_data(shares->rooms, shares);
		g_set_object(&shares->rooms, rooms);
		if (rooms != NULL)
			g_signal_connect_swapped(rooms, "items-changed", G_CALLBACK(on_room_items), shares);
	}
	look_later(shares);
#ifdef __ANDROID__
	publish_now(shares);
#endif
}

/*
 * lattice_gtk_share_start:
 *
 * The window is there: takes what other apps share from now on, and what
 * started lattice.
 */
void
lattice_gtk_share_start(
	LatticeGtkBackend *self
){
	if (self->shares != NULL || self->window == NULL)
		return;
	self->shares = g_new0(LatticeGtkShares, 1);
	self->shares->backend = self;
	self->shares->cancel = g_cancellable_new();
	g_queue_init(&self->shares->waiting);
#ifdef __ANDROID__
	self->shares->publish_cancel = g_cancellable_new();
	g_signal_connect_swapped(lattice_app_get_config(self->app), "changed::ui.share_rooms", G_CALLBACK(publish_now),
	                         self->shares);
	lattice_gtk_window_follow_front(self->window, G_CALLBACK(on_front), self);
	libredroid_share_listen(GTK_WINDOW(self->window), on_shared, self, NULL);
#endif
	lattice_gtk_share_follow(self);
}

/*
 * lattice_gtk_share_teardown:
 *
 * The frontend closes.  What Android offers stays: a share starts lattice.
 */
void
lattice_gtk_share_teardown(
	LatticeGtkBackend *self
){
	LatticeGtkShares *shares = g_steal_pointer(&self->shares);

	if (shares == NULL)
		return;
	g_cancellable_cancel(shares->cancel);
	g_object_unref(shares->cancel);
	g_clear_handle_id(&shares->idle_id, g_source_remove);
	if (shares->picker != NULL)
		g_signal_handlers_disconnect_by_func(shares->picker, G_CALLBACK(on_picker_closed),
		                                     g_object_get_data(G_OBJECT(shares->picker), "lattice-share"));
	g_clear_weak_pointer(&shares->picker);
	if (shares->rooms != NULL)
		g_signal_handlers_disconnect_by_data(shares->rooms, shares);
	g_clear_object(&shares->rooms);
	if (shares->drafts != NULL)
		g_signal_handlers_disconnect_by_data(shares->drafts, shares);
	g_clear_object(&shares->drafts);
	g_queue_clear_full(&shares->waiting, share_free);
#ifdef __ANDROID__
	g_signal_handlers_disconnect_by_data(lattice_app_get_config(self->app), shares);
	g_clear_handle_id(&shares->publish_id, g_source_remove);
	g_cancellable_cancel(shares->publish_cancel);
	g_object_unref(shares->publish_cancel);
	g_free(shares->published);
#endif
	g_free(shares);
}

/* ── make gui-smoke ──────────────────────────────────────────────────── */

static gboolean
smoke_report(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	Picker *p = self->shares->picker != NULL ? g_object_get_data(G_OBJECT(self->shares->picker), "lattice-share") : NULL;
	GtkWidget *row;
	guint n = 0;

	/* the rooms come from another thread; the script's own limit ends this */
	if (p == NULL || gtk_list_box_get_row_at_index(GTK_LIST_BOX(p->list), 0) == NULL)
		return G_SOURCE_CONTINUE;
	for (row = gtk_widget_get_first_child(p->list); row != NULL; row = gtk_widget_get_next_sibling(row))
		n += GTK_IS_LIST_BOX_ROW(row) ? 1 : 0;
	g_print("gui-smoke: share: %u rooms to choose from\n", n);
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_SHARE"), "pick") != 0)
		return G_SOURCE_REMOVE;
	row = GTK_WIDGET(gtk_list_box_get_row_at_index(GTK_LIST_BOX(p->list), 0));
	g_print("gui-smoke: share: picked %s\n", (const gchar *)g_object_get_data(G_OBJECT(row), "lattice-room"));
	on_picker_row(GTK_LIST_BOX(p->list), GTK_LIST_BOX_ROW(row), p);
	g_print("gui-smoke: share: room %s, composer \"%s\"\n", self->chat->room_id,
	        lattice_gtk_composer_peek_text(self->chat));
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_share_smoke_start:
 *
 * LATTICE_GUI_SMOKE_SHARE=ask|pick (the demo): a link is shared; the
 * question for the room stays open, or its first room is taken.
 */
void
lattice_gtk_share_smoke_start(
	LatticeGtkBackend *self
){
	lattice_gtk_share_take(self, "@nobody:nowhere !gone:nowhere", "A page", "https://example.org/shared", NULL, NULL);
	g_timeout_add(100, smoke_report, self);
}
