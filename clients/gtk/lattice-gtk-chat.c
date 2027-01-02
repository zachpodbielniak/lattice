/* lattice-gtk-chat.c - the conversation: header, transcript, follow, menu
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One conversation view per window.  Opening a room binds it to that
 * room's LatticeTimelineModel (rows from lattice-gtk-timeline.c) and
 * LatticeChatController (the composer, lattice-gtk-composer.c).
 *
 * Following the bottom is LatticeFollow's decision; this file only
 * reports the three events it asks for and scrolls when it says so:
 *
 *   - the reader scrolled: value-changed, counted as the reader's only
 *     when a wheel, scrollbar or key moved it (GtkListView also moves the
 *     value itself while it re-anchors rows, which must not disarm);
 *   - the layout changed: notify::upper and notify::page-size (GTK4
 *     lays out from the frame clock, so an idle would read stale values);
 *   - items arrived at the end: the timeline's items-changed.
 *
 * The "jump to latest" pill is LatticeFollow:pill-visible, its label the
 * unseen count.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* narrower than this the composer's text would get less than a few words
 * between its buttons, which are larger in the touch layout */
#define COMPOSER_ROOM_PX (460)
#define COMPOSER_ROOM_TOUCH_PX (600)

/* How long after a wheel, drag or key a scroll counts as the reader's. */
#define USER_SCROLL_WINDOW_US (400 * 1000)
/* a finger pulled down this far at the top means it: older history */
#define TOUCH_PULL_PX (24.0)

/* Pages in a row that may add no visible row (reactions, edits, hidden
 * events) before filling the view gives up; the reader scrolling up
 * still asks for more. */
#define OLDER_EMPTY_PAGES_MAX (10)

/* ── following the bottom ────────────────────────────────────────────── */

static GtkAdjustment *
vadjustment(
	LatticeGtkChat *chat
){
	return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(chat->scroller));
}

/*
 * stop_glide:
 *
 * The view is placed from here on: a glide after a finger ends, and the
 * rows measured on the way are not taken for the reader's scrolling.
 */
static void
stop_glide(
	LatticeGtkChat *chat
){
	if (!chat->widgets_gone && lattice_gtk_touch_stop_glide(chat->scroller))
		chat->user_scroll_until = 0;
}

/*
 * gliding_up:
 *
 * Whether a key's or the wheel's glide takes the reader up just now.  Its
 * first pixels still count as the bottom (the follower's threshold), and a
 * layout that changes then must not take the view back there.
 */
static gboolean
gliding_up(
	LatticeGtkChat *chat
){
	return !chat->widgets_gone &&
	       (lattice_gtk_chat_smooth_remaining(chat) < 0.0 || lattice_gtk_wheel_remaining(chat->scroller) < 0.0);
}

/*
 * keep_at_bottom:
 *
 * Shows the newest row: GtkListView first brings the last item into view
 * (rows are realised lazily, so the adjustment's upper is an estimate
 * until then), then the adjustment goes to its end.  Later layout passes
 * that grow upper are followed through notify::upper.
 */
static void
keep_at_bottom(
	LatticeGtkChat *chat
){
	GtkAdjustment *adj;
	guint n;

	if (chat->timeline == NULL)
		return;
	n = g_list_model_get_n_items(G_LIST_MODEL(chat->timeline));
	/* the bottom wins over a wheel glide under way */
	if (!chat->widgets_gone)
		lattice_gtk_wheel_stop(chat->scroller);
	chat->programmatic = TRUE;
	if (n > 0)
		gtk_list_view_scroll_to(chat->view, n - 1, GTK_LIST_SCROLL_NONE, NULL);
	adj = vadjustment(chat);
	gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
	chat->programmatic = FALSE;
}

/*
 * lattice_gtk_chat_scroll_to_bottom:
 *
 * The reader asked for the newest row (the pill, a key, a message sent, a
 * room opened): it wins over a glide under way and over a jump that has not
 * come to rest (`g g` and then `G`).  The bottom is followed from here on,
 * so rows measured only now do not leave the view short of it.
 */
void
lattice_gtk_chat_scroll_to_bottom(
	LatticeGtkChat *chat
){
	stop_glide(chat);
	lattice_gtk_chat_smooth_stop(chat);
	g_clear_handle_id(&chat->jump_id, g_source_remove);
	/* a scrollbar held down stays the reader's until it is let go */
	if (chat->user_scroll_until != G_MAXINT64)
		chat->user_scroll_until = 0;
	lattice_follow_jump_to_bottom(chat->follow);
	keep_at_bottom(chat);
}

/* How long a jump takes to come to rest: a few frames of rows being
 * realised and measured. */
#define JUMP_REST_MS (400)

/* The jump came to rest: at the bottom after all, it is followed again. */
static gboolean
on_jump_rest(
	gpointer user_data
){
	LatticeGtkChat *chat = user_data;
	GtkAdjustment *adj;

	chat->jump_id = 0;
	if (chat->widgets_gone)
		return G_SOURCE_REMOVE;
	adj = vadjustment(chat);
	lattice_follow_user_scrolled(chat->follow, gtk_adjustment_get_value(adj), gtk_adjustment_get_page_size(adj),
	                             gtk_adjustment_get_upper(adj));
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_chat_leave_bottom:
 *
 * The transcript is about to go to a place of the reader's choice (a found
 * message, the message cursor).  Rows far from the ones on screen are
 * measured on the way, which changes the layout: following the bottom stops
 * first, or that would scroll straight back to the end.  Where the jump ends
 * at the bottom after all, it is followed again.
 */
void
lattice_gtk_chat_leave_bottom(
	LatticeGtkChat *chat
){
	lattice_follow_leave_bottom(chat->follow);
	lattice_gtk_chat_smooth_stop(chat);
	lattice_gtk_wheel_stop(chat->scroller);
	stop_glide(chat);
	g_clear_handle_id(&chat->jump_id, g_source_remove);
	chat->jump_id = g_timeout_add(JUMP_REST_MS, on_jump_rest, chat);
}

/*
 * lattice_gtk_chat_reader_scrolls:
 *
 * A key scrolls the transcript, or it glides on after one: the reader's
 * scroll, like the wheel's (a layout that changes meanwhile does not take
 * them back to the bottom).
 */
void
lattice_gtk_chat_reader_scrolls(
	LatticeGtkChat *chat
){
	chat->user_scroll_until = MAX(chat->user_scroll_until, g_get_monotonic_time() + USER_SCROLL_WINDOW_US);
}

/*
 * lattice_gtk_chat_scroll_to_message:
 *
 * Shows the row at @position (a message that was searched for).
 */
void
lattice_gtk_chat_scroll_to_message(
	LatticeGtkChat *chat,
	guint           position
){
	lattice_gtk_chat_leave_bottom(chat);
	gtk_list_view_scroll_to(chat->view, position, GTK_LIST_SCROLL_FOCUS, NULL);
}

/* ── older history ───────────────────────────────────────────────────── */

static void load_older_page(LatticeGtkChat *chat);

/*
 * fill_history:
 *
 * A transcript shorter than its view has no scrollbar, so the reader
 * cannot reach the top to ask for older messages: after a gap (a night
 * offline gives a `limited` sync) a room would show only what came since.
 * While the rows do not fill the view, the next older page is loaded.
 * Room chats only: a thread chat's history is its thread's.
 */
static void
fill_history(
	LatticeGtkChat *chat
){
	GtkAdjustment *adj;
	gdouble page;

	if (chat->widgets_gone || chat->room_id == NULL || chat->thread_root != NULL || chat->timeline == NULL ||
	    chat->older_cancel == NULL || chat->older_loading || chat->older_empty >= OLDER_EMPTY_PAGES_MAX)
		return;
	adj = vadjustment(chat);
	page = gtk_adjustment_get_page_size(adj);
	/* not laid out yet; notify::page-size comes back here */
	if (page <= 0.0)
		return;
	if (gtk_adjustment_get_upper(adj) > page + 1.0)
		return;
	load_older_page(chat);
}

/* One page finished: count whether it added rows, then fill on. */
static void
on_older_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;
	LatticeGtkChat *chat;
	guint now;

	/* cancelled: the room closed or the chat is gone; touch nothing */
	if (!lattice_app_load_older_finish(LATTICE_APP(source), result, &error) &&
	    g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	chat = user_data;
	chat->older_loading = FALSE;
	if (error != NULL)
	{
		/* the library logged why; filling stops, scrolling up retries */
		chat->older_empty = OLDER_EMPTY_PAGES_MAX;
		return;
	}
	now = chat->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(chat->timeline)) : 0;
	chat->older_empty = (now > chat->older_before) ? 0 : chat->older_empty + 1;
	fill_history(chat);
}

/* Asks the library for one older page of the open room, if one can come. */
static void
load_older_page(
	LatticeGtkChat *chat
){
	if (chat->room_id == NULL || chat->older_cancel == NULL || chat->older_loading ||
	    !lattice_app_can_load_older(chat->backend->app, chat->room_id))
		return;
	chat->older_loading = TRUE;
	chat->older_before = g_list_model_get_n_items(G_LIST_MODEL(chat->timeline));
	lattice_app_load_older_async(chat->backend->app, chat->room_id, chat->older_cancel, on_older_page, chat);
}

static void
on_value_changed(
	GtkAdjustment *adj,
	gpointer       user_data
){
	LatticeGtkChat *chat;
	gboolean at_bottom;

	chat = user_data;
	/* the rows moved under the toolbar: it goes (the pointer brings it back) */
	lattice_gtk_message_toolbar_clear(chat);
	if (chat->programmatic)
		return;
	at_bottom = lattice_follow_is_at_bottom(gtk_adjustment_get_value(adj), gtk_adjustment_get_page_size(adj),
	                                        gtk_adjustment_get_upper(adj),
	                                        lattice_follow_get_threshold(chat->follow));
	/* reaching the bottom always re-arms; leaving it only by the reader's hand */
	if (at_bottom || g_get_monotonic_time() < chat->user_scroll_until)
		lattice_follow_user_scrolled(chat->follow, gtk_adjustment_get_value(adj),
		                             gtk_adjustment_get_page_size(adj), gtk_adjustment_get_upper(adj));
	/* the reader reached the top: older history (back-pagination) */
	if (chat->room_id != NULL && gtk_adjustment_get_value(adj) < gtk_adjustment_get_page_size(adj) / 4 &&
	    g_get_monotonic_time() < chat->user_scroll_until)
	{
		if (chat->thread_root == NULL)
		{
			chat->older_empty = 0;
			load_older_page(chat);
		}
		else
			lattice_app_load_older(chat->backend->app, chat->room_id);
	}
}

static void
on_layout_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat;
	GtkAdjustment *adj;

	(void)pspec;
	chat = user_data;
	adj = GTK_ADJUSTMENT(object);
	if (lattice_follow_layout_changed(chat->follow, gtk_adjustment_get_value(adj),
	                                  gtk_adjustment_get_page_size(adj), gtk_adjustment_get_upper(adj)) &&
	    !gliding_up(chat))
		keep_at_bottom(chat);	/* still shorter than the view: older history until it is not */
	fill_history(chat);
}

/* The reader's own input: a wheel or touchpad scroll, a scrollbar drag, a key. */
static gboolean
on_user_scroll(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	LatticeGtkChat *chat;
	GtkAdjustment *adj;

	(void)controller;
	(void)dx;
	chat = user_data;
	/* the hand wins over a key's glide */
	lattice_gtk_chat_smooth_stop(chat);
	chat->user_scroll_until = g_get_monotonic_time() + USER_SCROLL_WINDOW_US;
	/* up while already at the top: the value cannot change, so
	 * value-changed never asks for older history; ask here */
	adj = vadjustment(chat);
	if (dy < 0.0 && chat->thread_root == NULL &&
	    gtk_adjustment_get_value(adj) < gtk_adjustment_get_page_size(adj) / 4)
	{
		chat->older_empty = 0;
		load_older_page(chat);
	}
	return FALSE;
}

/* A wheel glide moved the transcript: the reader's scroll, for as long as it glides. */
static void
on_wheel_glide(
	gpointer user_data
){
	LatticeGtkChat *chat = user_data;

	lattice_gtk_chat_smooth_stop(chat);
	chat->user_scroll_until = MAX(chat->user_scroll_until, g_get_monotonic_time() + USER_SCROLL_WINDOW_US);
}

/*
 * on_touch_scroll:
 *
 * A finger moves the transcript, or it glides on after one: the reader's
 * scroll, like the wheel's.  Pulled down (@pulled) at the top, where the
 * value cannot change, it asks for older history.
 */
static void
on_touch_scroll(
	gdouble  pulled,
	gpointer user_data
){
	LatticeGtkChat *chat = user_data;
	GtkAdjustment *adj;

	lattice_gtk_chat_smooth_stop(chat);
	chat->user_scroll_until = MAX(chat->user_scroll_until, g_get_monotonic_time() + USER_SCROLL_WINDOW_US);
	adj = vadjustment(chat);
	if (pulled > TOUCH_PULL_PX && chat->thread_root == NULL &&
	    gtk_adjustment_get_value(adj) < gtk_adjustment_get_page_size(adj) / 4)
	{
		chat->older_empty = 0;
		load_older_page(chat);
	}
}

static void
on_scrollbar_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkChat *chat;

	(void)gesture;
	(void)n_press;
	(void)x;
	(void)y;
	chat = user_data;
	lattice_gtk_chat_smooth_stop(chat);
	/* a drag can last; renewed on every value change while it does */
	chat->user_scroll_until = G_MAXINT64;
}

static void
on_scrollbar_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkChat *chat;

	(void)gesture;
	(void)n_press;
	(void)x;
	(void)y;
	chat = user_data;
	chat->user_scroll_until = g_get_monotonic_time() + USER_SCROLL_WINDOW_US;
}

static void
on_pill_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_chat_scroll_to_bottom(chat);
}

static void
on_unseen(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat;
	guint unseen;
	g_autofree gchar *text = NULL;

	(void)object;
	(void)pspec;
	chat = user_data;
	unseen = lattice_follow_get_unseen(chat->follow);
	if (unseen == 0)
		text = g_strdup("Jump to latest");
	else
		text = g_strdup_printf("%u new message%s", unseen, unseen == 1 ? "" : "s");
	gtk_label_set_text(GTK_LABEL(chat->pill_label), text);
}

/*
 * on_pill_visible:
 *
 * The pill went away: the reader scrolled (or jumped) back down to the
 * newest message, which is seen now.  Before, only a new message or the
 * window regaining focus marked the room read, so messages read by
 * scrolling down stayed unread.
 */
static void
on_pill_visible(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat;

	(void)pspec;
	chat = user_data;
	if (!lattice_follow_get_pill_visible(LATTICE_FOLLOW(object)))
		lattice_gtk_chat_mark_seen(chat);
}

/*
 * on_items_changed:
 *
 * New rows at the live end: LatticeFollow decides whether to scroll and
 * counts them for the pill when the reader is elsewhere.  Own messages
 * always scroll (sending re-arms).
 */
static void
on_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeGtkChat *chat;
	guint n;
	gboolean own;

	chat = user_data;
	n = g_list_model_get_n_items(model);
	if (added <= removed || position + added != n || n == 0)
		return;
	{
		g_autoptr(LatticeTimelineItem) last = g_list_model_get_item(model, n - 1);

		own = lattice_timeline_item_get_is_own(last);
	}
	if (lattice_follow_items_added(chat->follow, added - removed, own))
	{
		if (own)
			stop_glide(chat);
		if (own || !gliding_up(chat))
			keep_at_bottom(chat);
	}
	lattice_gtk_chat_mark_seen(chat);
}

/*
 * lattice_gtk_chat_mark_seen:
 *
 * The read marker follows what the user actually sees: the bottom of this
 * room (or thread), in a window that has the focus, while the app lock is
 * open.  Nothing is marked read behind the lock page, in a window that is
 * hidden in the tray or while another one is in use; unlocking and coming
 * back call lattice_gtk_mark_all_seen().
 */
void
lattice_gtk_chat_mark_seen(
	LatticeGtkChat *chat
){
	if (chat == NULL || chat->widgets_gone || chat->room_id == NULL || chat->follow == NULL ||
	    chat->backend->app == NULL || lattice_gtk_is_locked(chat->backend))
		return;
	if (lattice_follow_get_pill_visible(chat->follow))
		return;
	/* a thread is no pane of its own: the window must be in use for it too */
	if (chat->thread_root != NULL && lattice_gtk_window_in_use(chat->backend))
		lattice_app_mark_thread_read(chat->backend->app, chat->room_id, chat->thread_root);
	else if (chat->thread_root == NULL && lattice_gtk_window_shows_room(chat->backend, chat->room_id))
		lattice_app_mark_read(chat->backend->app, chat->room_id);
}

/*
 * lattice_gtk_mark_all_seen:
 *
 * The user is back (the lock opened, the window has the focus again):
 * what every pane and the open thread show at their bottom is seen now.
 */
void
lattice_gtk_mark_all_seen(
	LatticeGtkBackend *self
){
	lattice_gtk_tiles_foreach(self, lattice_gtk_chat_mark_seen);
	lattice_gtk_chat_mark_seen(lattice_gtk_threads_get_chat(self));
}

/*
 * connection_line:
 *
 * What the room list's header says while the account is not up to date
 * ("Connecting…", "Syncing…"), or NULL.  In a narrow window an open
 * conversation covers the room list, and one that misses the newest
 * messages looked complete.
 */
static const gchar *
connection_line(
	LatticeGtkChat *chat
){
	LatticeSyncState state = lattice_app_get_sync_state(chat->backend->app);
	const gchar *status = lattice_app_get_sync_status(chat->backend->app);

	if (!chat->narrow || chat->room_id == NULL || state == LATTICE_SYNC_STATE_ONLINE ||
	    state == LATTICE_SYNC_STATE_SIGNED_OUT)
		return NULL;
	return status != NULL ? status : lattice_sync_state_get_label(state);
}

/*
 * lattice_gtk_chat_update_subtitle:
 *
 * The header's second line: on a phone that the account is not up to
 * date, else who is typing (from the library) while anyone is, otherwise
 * the topic or address; and the same "Alice is typing…" just above the
 * composer, where the eye is while writing (as other chat clients show
 * it).  Plain text.
 */
void
lattice_gtk_chat_update_subtitle(
	LatticeGtkChat *chat
){
	g_autofree gchar *typing = NULL;
	LatticeConfig *config;

	if (chat->widgets_gone)
		return;
	config = lattice_app_get_config(chat->backend->app);
	if (chat->room_id != NULL && lattice_config_get_boolean(config, "ui.show_typing"))
		typing = lattice_app_get_typing_label(chat->backend->app, chat->room_id);
	/* a direct chat: the other person's presence and status, else the topic */
	{
		g_autofree gchar *presence_line = NULL;
		const gchar *connection = connection_line(chat);

		if (chat->presence_item != NULL)
			presence_line = lattice_presence_describe(lattice_room_list_item_get_presence(chat->presence_item),
			                                          lattice_room_list_item_get_status_message(chat->presence_item));
		adw_window_title_set_subtitle(chat->title, connection != NULL ? connection
		                              : typing != NULL ? typing
		                              : presence_line != NULL ? presence_line
		                              : (chat->topic_line != NULL ? chat->topic_line : ""));
	}
	if (chat->typing_revealer != NULL)
	{
		/* keep the last text while it fades out */
		if (typing != NULL)
			gtk_label_set_text(GTK_LABEL(chat->typing_label), typing);
		gtk_revealer_set_reveal_child(GTK_REVEALER(chat->typing_revealer), typing != NULL);
	}
}

/*
 * on_room_command:
 *
 * /directory and /export are the frontend's: open the directory with
 * the search, or the export dialog.  The rest are the library's (the
 * sync bridge).
 */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	LatticeGtkBackend *self;

	self = user_data;
	if (lattice_gtk_call_command(self, lattice_chat_controller_get_room_id(controller), command, argument))
		return TRUE;
	/* /search, /searchall, /find, /query: the search commands */
	if (self->commands != NULL && lattice_commands_run_slash(self->commands, command, argument))
		return TRUE;
	if (g_strcmp0(command, "sticker") == 0 && self->chat != NULL)
	{
		lattice_gtk_emote_sticker_command(self->chat, argument);
		return TRUE;
	}
	if (g_strcmp0(command, "export") == 0)
	{
		/* the dialog asks for the rest (format, range, media, the path) */
		lattice_gtk_export_show(self, lattice_chat_controller_get_room_id(controller));
		return TRUE;
	}
	if (g_strcmp0(command, "read") == 0)
	{
		lattice_gtk_file_preview_show_newest(self, G_LIST_MODEL(lattice_chat_controller_get_timeline(controller)));
		return TRUE;
	}
	if (g_strcmp0(command, "threads") == 0)
	{
		lattice_gtk_threads_open_list(self);
		return TRUE;
	}
	if (g_strcmp0(command, "space") == 0)
	{
		lattice_gtk_spaces_command(self, argument);
		return TRUE;
	}
	if (g_strcmp0(command, "acl") == 0 || g_strcmp0(command, "restricted") == 0 || g_strcmp0(command, "upgrade") == 0)
	{
		lattice_gtk_room_settings_show(self, lattice_chat_controller_get_room_id(controller));
		return TRUE;
	}
	if (g_strcmp0(command, "pushers") == 0)
	{
		lattice_gtk_account_admin_show(self);
		return TRUE;
	}
	if (g_strcmp0(command, "plugins") == 0)
	{
		adw_dialog_present(lattice_gtk_prefs_new(self, "plugins"), self->window);
		return TRUE;
	}
	if (g_strcmp0(command, "lock") == 0)
	{
		lattice_gtk_lock_now(self);
		return TRUE;
	}
	if (g_strcmp0(command, "lockpin") == 0)
	{
		lattice_gtk_lock_settings_show(self);
		return TRUE;
	}
	if (g_strcmp0(command, "preview") == 0)
	{
		g_autofree gchar *target = g_strstrip(g_strdup(argument != NULL ? argument : ""));

		lattice_gtk_room_preview_show(self, target);
		return TRUE;
	}
	if (g_strcmp0(command, "directory") != 0 || lattice_app_get_active_account(self->app) == NULL)
		return FALSE;
	lattice_gtk_directory_show(self, argument);
	return TRUE;
}

/* ── members ─────────────────────────────────────────────────────────── */

/*
 * lattice_gtk_chat_member_name:
 *
 * A user's display name in the open room, for the read receipts; the user id
 * when the room does not list them.
 */
const gchar *
lattice_gtk_chat_member_name(
	LatticeGtkChat *chat,
	const gchar    *user_id
){
	GListModel *members;
	guint i;

	members = lattice_app_get_members(chat->backend->app, chat->room_id);
	if (members == NULL)
		return user_id;
	for (i = 0; i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(m), user_id) == 0)
			return lattice_member_get_display_name(m); /* the list keeps it */
	}
	return user_id;
}

/**
 * lattice_gtk_chat_member_avatar:
 *
 * A user's avatar (an mxc URI) in the open room, for the read receipts
 * on the right of a row; %NULL without one or when the room does not
 * list them (the avatar shows initials).
 */
const gchar *
lattice_gtk_chat_member_avatar(
	LatticeGtkChat *chat,
	const gchar    *user_id
){
	GListModel *members;
	guint i;

	members = lattice_app_get_members(chat->backend->app, chat->room_id);
	if (members == NULL)
		return NULL;
	for (i = 0; i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		if (g_strcmp0(lattice_member_get_user_id(m), user_id) == 0)
			return lattice_member_get_avatar_mxc(m); /* the list keeps it */
	}
	return NULL;
}

/* ── the message menu ────────────────────────────────────────────────── */

/* Unparents a closed popover once GTK is done with it. */
static gboolean
unparent_later(
	gpointer data
){
	GtkWidget *popover;

	popover = data;
	if (gtk_widget_get_parent(popover) != NULL)
		gtk_widget_unparent(popover);
	g_object_unref(popover);
	return G_SOURCE_REMOVE;
}

static void
on_popover_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	(void)user_data;
	g_idle_add(unparent_later, g_object_ref(popover));
}

/*
 * lattice_gtk_chat_popover_at:
 *
 * A popover parented to the overlay around the scroller, never to a row
 * or the list (AGENTS.md: a popover closing hands focus to its parent,
 * and focus on the list scrolls it to the top), pointing at (@x, @y) in
 * @anchor's coordinates.
 */
GtkWidget *
lattice_gtk_chat_popover_at(
	LatticeGtkChat *chat,
	GtkWidget      *anchor,
	gdouble         x,
	gdouble         y,
	GtkWidget      *child
){
	GtkWidget *popover;
	graphene_point_t in;
	graphene_point_t out;
	GdkRectangle rect;

	popover = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(popover), child);
	gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
	gtk_widget_set_parent(popover, chat->overlay);
	in.x = (gfloat)x;
	in.y = (gfloat)y;
	if (!gtk_widget_compute_point(anchor, chat->overlay, &in, &out))
	{
		out.x = 0;
		out.y = 0;
	}
	rect.x = (gint)out.x;
	rect.y = (gint)out.y;
	rect.width = 1;
	rect.height = 1;
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &rect);
	gtk_popover_set_position(GTK_POPOVER(popover), GTK_POS_BOTTOM);
	g_signal_connect(popover, "closed", G_CALLBACK(on_popover_closed), NULL);
	return popover;
}

/* Reacts with @key to the message the chooser was opened for. */
static void
react_with(
	GtkWidget   *chooser,
	const gchar *key
){
	LatticeGtkTarget *target = g_object_get_data(G_OBJECT(chooser), "lattice-target");
	g_autoptr(GError) error = NULL;
	const gchar *event_id;

	event_id = g_object_get_data(G_OBJECT(chooser), "lattice-event");
	if (lattice_gtk_target_check(target) &&
	    !lattice_chat_controller_toggle_reaction(target->controller, event_id, key, &error))
		lattice_gtk_target_toast(target, error->message);
}

static void
on_emoji_picked(
	GtkEmojiChooser *chooser,
	const gchar     *text,
	gpointer         user_data
){
	(void)user_data;
	react_with(GTK_WIDGET(chooser), text);
}

static void
on_custom_emoji_picked(
	LatticeGtkChat *chat,
	GtkWidget      *chooser,
	LatticeSticker *emoji
){
	(void)chat;
	react_with(chooser, lattice_sticker_get_url(emoji));
}

/*
 * lattice_gtk_chat_react_picker:
 *
 * An emoji chooser that reacts to @event_id with the chosen emoji, one of
 * GTK's or one of the room's own.  Returns it, or NULL without an event.
 */
GtkWidget *
lattice_gtk_chat_react_picker(
	LatticeGtkChat *chat,
	const gchar    *event_id,
	GtkWidget      *anchor,
	gdouble         x,
	gdouble         y
){
	GtkWidget *chooser;
	graphene_point_t in;
	graphene_point_t out;
	GdkRectangle rect;

	if (event_id == NULL)
		return NULL;
	chooser = gtk_emoji_chooser_new();
	lattice_gtk_touch_browse_first(chooser);
	lattice_gtk_emoji_extend_chooser(chat, chooser, on_custom_emoji_picked);
	g_object_set_data_full(G_OBJECT(chooser), "lattice-event", g_strdup(event_id), g_free);
	gtk_widget_set_parent(chooser, chat->overlay);
	in.x = (gfloat)x;
	in.y = (gfloat)y;
	if (!gtk_widget_compute_point(anchor, chat->overlay, &in, &out))
	{
		out.x = 0;
		out.y = 0;
	}
	rect.x = (gint)out.x;
	rect.y = (gint)out.y;
	rect.width = 1;
	rect.height = 1;
	gtk_popover_set_pointing_to(GTK_POPOVER(chooser), &rect);
	g_object_set_data_full(G_OBJECT(chooser), "lattice-target", lattice_gtk_target_new(chat),
	                       (GDestroyNotify)lattice_gtk_target_free);
	g_signal_connect(chooser, "emoji-picked", G_CALLBACK(on_emoji_picked), NULL);
	g_signal_connect(chooser, "closed", G_CALLBACK(on_popover_closed), NULL);
	gtk_popover_popup(GTK_POPOVER(chooser));
	return chooser;
}

/* ── opening rooms ───────────────────────────────────────────────────── */

static void apply_width(LatticeGtkChat *chat);

/* Reads the appearance options rows depend on. */
static void
read_options(
	LatticeGtkChat *chat
){
	LatticeConfig *config;
	g_autofree gchar *format = NULL;

	config = lattice_app_get_config(chat->backend->app);
	chat->compact = lattice_config_get_boolean(config, "ui.compact");
	chat->show_avatars = lattice_config_get_boolean(config, "ui.show_avatars");
	chat->show_receipts = lattice_config_get_boolean(config, "ui.show_read_receipts");
	lattice_gtk_timeline_set_tab_width((gint)lattice_config_get_int(config, "ui.tab_width"));
	format = lattice_config_get_string(config, "ui.time_format");
	chat->time_format = lattice_time_format_from_string(format);
	apply_width(chat);
}

/*
 * apply_width:
 *
 * The message column's width: ui.chat_width pixels at most (at least
 * 360), or with ui.chat_width 0, ui.chat_fill percent of the
 * conversation's width as it is now (chat->pane_width, from on_resized()),
 * so the column follows the window; in a narrow window it is all of it.
 * The composer is clamped the same.
 */
static void
apply_width(
	LatticeGtkChat *chat
){
	LatticeConfig *config = lattice_app_get_config(chat->backend->app);
	gint64 fixed = lattice_config_get_int(config, "ui.chat_width");
	gint width;

	if (fixed > 0)
		width = (gint)MAX(fixed, 360);
	else
	{
		gint64 fill = CLAMP(lattice_config_get_int(config, "ui.chat_fill"), 40, 100);

		width = (chat->pane_width > 0) ? (gint)(chat->pane_width * fill / 100) : 760;
		width = MAX(width, 360);
		/* a phone's screen is the column */
		if (chat->narrow && chat->pane_width > 0)
			width = MAX(chat->pane_width, 360);
	}
	if (adw_clamp_scrollable_get_maximum_size(chat->clamp) != width)
		adw_clamp_scrollable_set_maximum_size(chat->clamp, width);
	if (chat->composer_clamp != NULL && adw_clamp_get_maximum_size(ADW_CLAMP(chat->composer_clamp)) != width)
		adw_clamp_set_maximum_size(ADW_CLAMP(chat->composer_clamp), width);
}

/* Whether the composer's buttons leave its text too little room: on a
 * phone, and in any pane that is as narrow (a thread, tiles). */
static gboolean
composer_is_narrow(
	LatticeGtkChat *chat
){
	gint width = chat->pane_width;

	if (chat->composer_clamp != NULL)
		width = MIN(width, adw_clamp_get_maximum_size(ADW_CLAMP(chat->composer_clamp)));
	return chat->narrow || (chat->pane_width > 0 &&
	                        width < (lattice_gtk_is_touch() ? COMPOSER_ROOM_TOUCH_PX : COMPOSER_ROOM_PX));
}

static gboolean
on_composer_width(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;

	(void)widget;
	(void)clock;
	if (!chat->widgets_gone)
		lattice_gtk_composer_set_narrow(chat, composer_is_narrow(chat));
	return G_SOURCE_REMOVE;
}

/* The conversation got a new width (a zero-height strip spans it). */
static void
on_resized(
	GtkDrawingArea *area,
	gint            width,
	gint            height,
	gpointer        user_data
){
	LatticeGtkChat *chat = user_data;

	(void)area;
	(void)height;
	if (width == chat->pane_width)
		return;
	chat->pane_width = width;
	apply_width(chat);
	/* not while the pane is being laid out */
	if (chat->composer_more != NULL && composer_is_narrow(chat) != gtk_widget_get_visible(chat->composer_more))
		gtk_widget_add_tick_callback(chat->root, on_composer_width, chat, NULL);
}

/*
 * lattice_gtk_chat_reload:
 *
 * Re-reads the options and rebuilds every row (after a preference
 * changed): the model is detached and attached again.
 */
void
lattice_gtk_chat_reload(
	LatticeGtkChat *chat
){
	g_autoptr(GtkSelectionModel) selection = NULL;

	read_options(chat);
	if (chat->timeline == NULL)
		return;
	gtk_list_view_set_model(chat->view, NULL);
	selection = GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(G_LIST_MODEL(chat->timeline))));
	gtk_list_view_set_model(chat->view, selection);
	lattice_gtk_chat_scroll_to_bottom(chat);
}

/* The room settings button.  Not on a phone, whose header has no room for
 * it: the room info pane, one button on, has the settings too. */
static void
show_details_button(
	LatticeGtkChat *chat
){
	gtk_widget_set_visible(chat->details_button, chat->room_id != NULL &&
	                       lattice_app_get_room(chat->backend->app, chat->room_id) != NULL &&
	                       !(chat->narrow && chat->info_button != NULL));
}

/*
 * lattice_gtk_chat_set_narrow:
 *
 * A narrow window (a phone) or a wide one: the composer's buttons, and
 * how wide a row's receipts column is.  The rows stay, so that turning a
 * phone does not lose the place.
 */
void
lattice_gtk_chat_set_narrow(
	LatticeGtkChat *chat,
	gboolean        narrow
){
	if (chat->widgets_gone || chat->narrow == narrow)
		return;
	chat->narrow = narrow;
	apply_width(chat);
	show_details_button(chat);
	lattice_gtk_chat_update_subtitle(chat);
	lattice_gtk_composer_set_narrow(chat, composer_is_narrow(chat));
	lattice_gtk_timeline_narrow_changed(chat);
	lattice_gtk_call_update(chat);
}

/* Detaches from the open room: its signals, the composer, the draft. */
/* The open direct chat's partner changed presence: the header follows. */
static void
on_presence_item_notify(
	GObject    *item,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)item;
	(void)pspec;
	lattice_gtk_chat_update_subtitle(user_data);
}

static void
close_room(
	LatticeGtkChat *chat
){
	if (chat->presence_item != NULL)
	{
		g_signal_handlers_disconnect_by_func(chat->presence_item, on_presence_item_notify, chat);
		g_clear_object(&chat->presence_item);
	}
	chat->toolbar_menus = 0;
	/* the sticker picker is this room's, and so is a sticker asked about */
	lattice_gtk_stickers_close(chat);
	g_clear_object(&chat->sticker_pending);
	/* a page still loading for this room must not reach the next one */
	if (chat->older_cancel != NULL)
		g_cancellable_cancel(chat->older_cancel);
	g_clear_object(&chat->older_cancel);
	chat->older_loading = FALSE;
	chat->older_empty = 0;
	g_clear_handle_id(&chat->jump_id, g_source_remove);
	lattice_gtk_cursor_clear(chat);
	lattice_gtk_chat_smooth_stop(chat);
	if (!chat->widgets_gone)
		lattice_gtk_wheel_stop(chat->scroller);
	lattice_gtk_message_toolbar_clear(chat);
	lattice_gtk_composer_unbind(chat);
	if (chat->timeline != NULL && chat->items_changed_id != 0)
		g_signal_handler_disconnect(chat->timeline, chat->items_changed_id);
	chat->items_changed_id = 0;
	if (!chat->widgets_gone)
		gtk_list_view_set_model(chat->view, NULL);
	g_clear_object(&chat->timeline);
	g_clear_object(&chat->controller);
	if (chat->room_item != NULL)
	{
		g_clear_signal_handler(&chat->room_flags_id, chat->room_item);
		g_clear_object(&chat->room_item);
	}
	g_clear_pointer(&chat->room_id, g_free);
	g_clear_pointer(&chat->thread_root, g_free);
	g_clear_pointer(&chat->topic_line, g_free);
	if (chat->call_banner != NULL)
		lattice_gtk_call_bind(chat, NULL);
	lattice_gtk_pinned_bar_bind(chat, NULL);
	if (!chat->widgets_gone)
	{
		lattice_gtk_live_bar_bind(chat, NULL);
		gtk_widget_set_visible(chat->details_button, FALSE);
		if (chat->threads_button != NULL)
			gtk_widget_set_visible(chat->threads_button, FALSE);
	}
}

/**
 * lattice_gtk_chat_close_room:
 * @chat: a pane
 *
 * Lets go of the open room (or thread): what was written is kept with it,
 * and the pane is empty.
 */
void
lattice_gtk_chat_close_room(
	LatticeGtkChat *chat
){
	close_room(chat);
	if (!chat->widgets_gone)
		gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "empty");
}

/* The header shield follows the room's trust (liblattice decides it). */
static void
on_room_flags(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat = user_data;

	if (chat->room_item == NULL || chat->widgets_gone)
		return;
	lattice_gtk_shield_update(chat->encrypted_icon,
	                          lattice_room_flags_get_trust(lattice_room_list_item_get_flags(chat->room_item)));
}

/*
 * lattice_gtk_chat_open_room:
 *
 * Shows @room_id: header from the room list item, transcript from the
 * room's timeline, composer from its controller (with its draft).
 */
void
lattice_gtk_chat_open_room(
	LatticeGtkChat *chat,
	const gchar    *room_id
){
	LatticeApp *app;
	LatticeRoomListItem *room;
	LatticeTimelineModel *timeline;
	g_autoptr(GtkSelectionModel) selection = NULL;
	g_autofree gchar *wanted = NULL;
	const gchar *topic;

	app = chat->backend->app;
	/* the same room of the same account: two accounts can both be in it, and
	 * each has a controller of its own */
	if (room_id != NULL && g_strcmp0(room_id, chat->room_id) == 0 &&
	    lattice_app_get_chat_controller(app, room_id) == chat->controller)
		return;
	/* the caller's may be the one that is let go of here */
	wanted = g_strdup(room_id);
	room_id = wanted;
	close_room(chat);
	timeline = lattice_app_get_timeline(app, room_id);
	room = lattice_room_list_model_lookup(lattice_app_get_rooms(app), room_id);
	if (timeline == NULL || room == NULL)
	{
		if (chat->widgets_gone)
			return;
		gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "empty");
		adw_window_title_set_title(chat->title, chat->thread_root == NULL && chat->home_bin != NULL &&
		                                        adw_bin_get_child(ADW_BIN(chat->home_bin)) != NULL ? "Home" : "lattice");
		adw_window_title_set_subtitle(chat->title, "");
		gtk_widget_set_visible(chat->encrypted_icon, FALSE);
		if (chat->info_button != NULL)
			gtk_widget_set_visible(chat->info_button, FALSE);
		return;
	}

	chat->room_id = g_strdup(room_id);
	chat->timeline = g_object_ref(timeline);
	chat->older_cancel = g_cancellable_new();
	chat->controller = g_object_ref(lattice_app_get_chat_controller(app, room_id));
	read_options(chat);
	lattice_gtk_composer_follow_scheduled(chat);

	/* header */
	adw_window_title_set_title(chat->title, lattice_room_list_item_get_name(room));
	topic = lattice_room_list_item_get_topic(room);
	if (topic == NULL)
		topic = lattice_room_list_item_get_canonical_alias(room);
	chat->topic_line = g_strdup(topic != NULL ? topic : "");
	if ((lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_DM) != 0 && chat->thread_root == NULL)
	{
		chat->presence_item = g_object_ref(room);
		g_signal_connect(room, "notify::presence", G_CALLBACK(on_presence_item_notify), chat);
		g_signal_connect(room, "notify::status-message", G_CALLBACK(on_presence_item_notify), chat);
	}
	lattice_gtk_chat_update_subtitle(chat);
	show_details_button(chat);
	if (chat->info_button != NULL)
		gtk_widget_set_visible(chat->info_button, TRUE);
	if (chat->threads_button != NULL)
		gtk_widget_set_visible(chat->threads_button, lattice_app_get_threads(app, room_id) != NULL);
	if (g_object_get_data(G_OBJECT(chat->controller), "lattice-gtk-hooked") == NULL)
	{
		/* once per controller: the app keeps them across room switches */
		g_signal_connect(chat->controller, "room-command", G_CALLBACK(on_room_command), chat->backend);
		g_object_set_data(G_OBJECT(chat->controller), "lattice-gtk-hooked", GINT_TO_POINTER(1));
	}
	chat->room_item = g_object_ref(room);
	chat->room_flags_id = g_signal_connect(room, "notify::flags", G_CALLBACK(on_room_flags), chat);
	on_room_flags(NULL, NULL, chat);

	/* transcript, following from the newest message */
	g_clear_object(&chat->follow);
	chat->follow = lattice_follow_new();
	g_object_bind_property(chat->follow, "pill-visible", chat->pill, "visible", G_BINDING_SYNC_CREATE);
	g_signal_connect(chat->follow, "notify::unseen", G_CALLBACK(on_unseen), chat);
	g_signal_connect(chat->follow, "notify::pill-visible", G_CALLBACK(on_pill_visible), chat);
	on_unseen(NULL, NULL, chat);
	selection = GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(G_LIST_MODEL(timeline))));
	gtk_list_view_set_model(chat->view, selection);
	chat->items_changed_id = g_signal_connect_after(timeline, "items-changed", G_CALLBACK(on_items_changed), chat);

	gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "room");
	lattice_gtk_composer_bind(chat);
	lattice_gtk_invite_bar_update(chat);
	lattice_gtk_tombstone_update(chat);
	lattice_gtk_live_bar_bind(chat, room_id);
	lattice_gtk_pinned_bar_bind(chat, room_id);
	if (chat->call_banner != NULL)
		lattice_gtk_call_bind(chat, room_id);
	lattice_gtk_chat_scroll_to_bottom(chat);
	/* a room whose loaded messages do not fill the view loads older ones */
	fill_history(chat);
	/* the room_opened hook and the read marker */
	lattice_app_open_room(app, room_id);
	/* the threads pane follows the open room */
	/* the threads pane follows the focused pane only (lattice-gtk-tiles.c) */
	if (chat == chat->backend->chat)
		lattice_gtk_threads_room_changed(chat->backend, room_id);
}

/*
 * lattice_gtk_chat_open_thread:
 *
 * Shows the thread of @root_id in @room_id in a thread chat (one made by
 * lattice_gtk_chat_new_thread()): the thread view as transcript, a
 * composer whose sends are thread replies; the thread is marked read.
 */
void
lattice_gtk_chat_open_thread(
	LatticeGtkChat *chat,
	const gchar    *room_id,
	const gchar    *root_id
){
	LatticeApp *app;
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeThread *thread;
	g_autoptr(GtkSelectionModel) selection = NULL;
	g_autofree gchar *subtitle = NULL;
	g_autofree gchar *wanted_room = g_strdup(room_id);
	g_autofree gchar *wanted_root = g_strdup(root_id);

	app = chat->backend->app;
	/* as lattice_gtk_chat_open_room(): the same thread of the same account */
	if (g_strcmp0(room_id, chat->room_id) == 0 && g_strcmp0(root_id, chat->thread_root) == 0 &&
	    lattice_app_get_thread_controller(app, room_id, root_id) == chat->controller)
		return;
	room_id = wanted_room;
	root_id = wanted_root;
	close_room(chat);
	timeline = lattice_app_get_thread_timeline(app, room_id, root_id);
	controller = lattice_app_get_thread_controller(app, room_id, root_id);
	if (timeline == NULL || controller == NULL)
	{
		gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "empty");
		return;
	}
	chat->room_id = g_strdup(room_id);
	chat->thread_root = g_strdup(root_id);
	chat->timeline = g_object_ref(timeline);
	chat->controller = g_object_ref(controller);
	read_options(chat);

	/* header: "Thread", and whose message started it */
	adw_window_title_set_title(chat->title, "Thread");
	thread = NULL;
	{
		GListModel *threads = lattice_app_get_threads(app, room_id);
		guint i;

		for (i = 0; threads != NULL && i < g_list_model_get_n_items(threads) && thread == NULL; i++)
		{
			g_autoptr(LatticeThread) t = g_list_model_get_item(threads, i);

			if (g_strcmp0(lattice_thread_get_root_id(t), root_id) == 0)
				thread = t;
		}
	}
	if (thread != NULL && lattice_thread_get_root_sender(thread) != NULL)
		subtitle = g_strdup_printf("Started by %s", lattice_thread_get_root_sender(thread));
	chat->topic_line = g_strdup(subtitle != NULL ? subtitle : "");
	adw_window_title_set_subtitle(chat->title, chat->topic_line);

	g_clear_object(&chat->follow);
	chat->follow = lattice_follow_new();
	g_object_bind_property(chat->follow, "pill-visible", chat->pill, "visible", G_BINDING_SYNC_CREATE);
	g_signal_connect(chat->follow, "notify::unseen", G_CALLBACK(on_unseen), chat);
	g_signal_connect(chat->follow, "notify::pill-visible", G_CALLBACK(on_pill_visible), chat);
	on_unseen(NULL, NULL, chat);
	selection = GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(G_LIST_MODEL(timeline))));
	gtk_list_view_set_model(chat->view, selection);
	chat->items_changed_id = g_signal_connect_after(timeline, "items-changed", G_CALLBACK(on_items_changed), chat);
	gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "room");
	lattice_gtk_composer_bind(chat);
	gtk_widget_set_visible(chat->invite_bar, FALSE);
	lattice_gtk_chat_scroll_to_bottom(chat);
	lattice_app_mark_thread_read(app, room_id, root_id);
}

/* ── building the view ───────────────────────────────────────────────── */

static void
on_sidebar_toggle(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	adw_overlay_split_view_set_show_sidebar(chat->backend->split,
	                                        !adw_overlay_split_view_get_show_sidebar(chat->backend->split));
}

static void
on_sign_in(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_login_show(chat->backend);
}

static void
on_details_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	if (chat->room_id != NULL)
		lattice_gtk_room_settings_show(chat->backend, chat->room_id);
}

/* "Try the offline demo": the library signs in to the demo account. */
static void
on_try_demo(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	lattice_app_activate_demo(chat->backend->app);
	gtk_widget_set_visible(GTK_WIDGET(button), FALSE);
	/* the showcase room (invitations sort first, and are no showcase) */
	if (!lattice_gtk_sidebar_select_room(chat->backend, LATTICE_DEMO_ROOM_ID))
		lattice_gtk_sidebar_select_first(chat->backend);
}

/*
 * lattice_gtk_chat_update_welcome:
 *
 * The page shown while no room is open, by the app's state: with a
 * signed-in account (or the demo) it says to pick a room and offers no
 * sign-in; without one it offers "Sign in" and the offline demo.  Runs
 * again whenever the active account or the rooms change: the page is
 * built before the stored accounts are loaded, and used to keep its
 * first state (asking a signed-in user to sign in).
 */
void
lattice_gtk_chat_update_welcome(
	LatticeGtkChat *chat
){
	LatticeAccount *account;
	LatticeTheme *theme;
	g_autofree gchar *desc = NULL;
	g_autofree gchar *label = NULL;

	if (chat == NULL || chat->welcome == NULL || !ADW_IS_STATUS_PAGE(chat->welcome) || chat->welcome_actions == NULL)
		return;
	theme = lattice_app_get_theme(chat->backend->app);
	account = lattice_app_get_demo(chat->backend->app) ? NULL : lattice_app_get_active_account(chat->backend->app);
	if (lattice_app_get_demo(chat->backend->app))
		desc = g_strdup("Pick a room on the left.\nThis is the offline demo: nothing leaves this computer.");
	else if (chat->backend->accounts_loading)
		desc = g_strdup_printf("Opening your accounts\xe2\x80\xa6\nlattice %s", lattice_get_version());
	else if (account != NULL)
	{
		label = lattice_account_get_label(account);
		desc = g_strdup_printf("Pick a room on the left.\nSigned in as %s \xc2\xb7 lattice %s", label,
		                       lattice_get_version());
	}
	else
		desc = g_strdup_printf("End-to-end encrypted Matrix chat.\nTheme: %s \xc2\xb7 lattice %s",
		                       lattice_theme_get_label(theme), lattice_get_version());
	/* a status page's description is markup: the account's label (its
	 * display name, as the homeserver gives it) and a theme's label are text */
	lattice_gtk_status_page_set_description_plain(chat->welcome, desc);
	gtk_widget_set_visible(chat->welcome_actions, !lattice_app_get_demo(chat->backend->app) && account == NULL &&
	                       !chat->backend->accounts_loading);
	/* with an account (or the demo), the dashboard where this pane holds it.
	 * Not while the accounts are being opened: it would say "All caught up"
	 * of rooms nobody has read yet, and be the slowest thing to draw behind
	 * the question for the passphrase. */
	if (chat->home_stack != NULL)
		gtk_stack_set_visible_child_name(GTK_STACK(chat->home_stack),
		                                 (lattice_app_get_demo(chat->backend->app) ||
		                                  (account != NULL && !chat->backend->accounts_loading)) &&
		                                 adw_bin_get_child(ADW_BIN(chat->home_bin)) != NULL ? "home" : "welcome");
}

static GtkWidget *
build_welcome(
	LatticeGtkChat *chat
){
	GtkWidget *status;
	GtkWidget *box;
	GtkWidget *actions;
	GtkWidget *note;
	GtkWidget *button;

	status = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(status), "user-available-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(status), "Welcome to lattice");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_halign(box, GTK_ALIGN_CENTER);
	actions = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_box_append(GTK_BOX(box), actions);
	chat->welcome_actions = actions;
	{
		button = gtk_button_new_with_label("Sign in");
		gtk_widget_add_css_class(button, "pill");
		gtk_widget_add_css_class(button, "suggested-action");
		g_signal_connect(button, "clicked", G_CALLBACK(on_sign_in), chat);
		gtk_box_append(GTK_BOX(actions), button);
		button = gtk_button_new_with_label("Try the offline demo");
		gtk_widget_add_css_class(button, "pill");
		g_signal_connect(button, "clicked", G_CALLBACK(on_try_demo), chat);
		gtk_box_append(GTK_BOX(actions), button);
	}
	note = gtk_label_new("Your keys never leave this device unencrypted.");
	gtk_widget_add_css_class(note, "lattice-time");
	gtk_box_append(GTK_BOX(box), note);
	adw_status_page_set_child(ADW_STATUS_PAGE(status), box);
	return status;
}

/* From here on only objects are touched, never widgets. */
static void
on_root_destroy(
	GtkWidget *widget,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)widget;
	chat = user_data;
	chat->widgets_gone = TRUE;
}

/*
 * The pane's widget is no more.  A pane that is closed by a click or a key
 * in it is freed while GTK still hands that event on, and holds the widget
 * until it is done: the widget's handlers have the chat until then, and it
 * goes here, after the last of them.
 */
static void
on_root_final(
	gpointer  user_data,
	GObject  *where
){
	LatticeGtkChat *chat = user_data;

	(void)where;
	chat->widgets_gone = TRUE;
	chat->root_there = FALSE;
	if (chat->freed)
		g_free(chat);
}

/* The header's room info button opens or closes the room info pane. */
static void
on_info_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_room_info_toggle(chat->backend);
}

static void
on_title_tapped(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkChat *chat = user_data;

	(void)n_press;
	(void)x;
	(void)y;
	/* shown with a room, and only then */
	if (chat->info_button == NULL || !gtk_widget_get_visible(chat->info_button))
		return;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	lattice_gtk_room_info_toggle(chat->backend);
}

/* The header's threads button opens or closes the threads pane. */
static void
on_threads_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_threads_toggle(chat->backend);
}

static void
on_thread_back(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_threads_show_list(chat->backend);
}

static void
on_thread_close(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;

	(void)button;
	chat = user_data;
	lattice_gtk_threads_close(chat->backend);
}

static LatticeGtkChat *
chat_build(
	LatticeGtkBackend *self,
	gboolean           thread
){
	LatticeGtkChat *chat;
	GtkWidget *header;
	GtkWidget *room;
	GtkWidget *pill_box;
	GtkEventController *scroll;
	GtkGesture *drag;
	g_autoptr(GtkListItemFactory) factory = NULL;
	GtkAdjustment *adj;

	chat = g_new0(LatticeGtkChat, 1);
	chat->backend = self;
	chat->attachments = g_ptr_array_new_with_free_func(g_free);
	chat->completion = lattice_composer_completion_new();
	chat->completion_active = -1;

	chat->root = adw_toolbar_view_new();
	header = adw_header_bar_new();
	chat->header = header;
	chat->title = ADW_WINDOW_TITLE(adw_window_title_new("lattice", NULL));
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), GTK_WIDGET(chat->title));
	if (!thread)
	{
		/* a finger on the room's name: the room info, as on every phone */
		GtkGesture *tap = gtk_gesture_click_new();

		gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(tap), TRUE);
		g_signal_connect(tap, "released", G_CALLBACK(on_title_tapped), chat);
		gtk_widget_add_controller(GTK_WIDGET(chat->title), GTK_EVENT_CONTROLLER(tap));
	}
	chat->sidebar_button = gtk_button_new_from_icon_name("sidebar-show-symbolic");
	gtk_widget_set_tooltip_text(chat->sidebar_button, "Rooms");
	gtk_widget_set_visible(chat->sidebar_button, FALSE);
	g_signal_connect(chat->sidebar_button, "clicked", G_CALLBACK(on_sidebar_toggle), chat);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), chat->sidebar_button);
	chat->encrypted_icon = gtk_image_new_from_icon_name("channel-secure-symbolic");
	gtk_widget_add_css_class(chat->encrypted_icon, "lattice-encrypted-badge");
	gtk_widget_set_tooltip_text(chat->encrypted_icon, "End-to-end encrypted");
	gtk_widget_set_visible(chat->encrypted_icon, FALSE);
	if (!thread)
	{
		/* the room info pane (lattice-gtk-room-info.c), rightmost */
		chat->info_button = gtk_button_new_from_icon_name("dialog-information-symbolic");
		gtk_widget_set_tooltip_text(chat->info_button, "Room info");
		gtk_widget_set_visible(chat->info_button, FALSE);
		g_signal_connect(chat->info_button, "clicked", G_CALLBACK(on_info_clicked), chat);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->info_button);
	}
	chat->details_button = gtk_button_new_from_icon_name("emblem-system-symbolic");
	gtk_widget_set_tooltip_text(chat->details_button, "Room settings");
	gtk_widget_set_visible(chat->details_button, FALSE);
	g_signal_connect(chat->details_button, "clicked", G_CALLBACK(on_details_clicked), chat);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->details_button);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->encrypted_icon);
	if (thread)
	{
		GtkWidget *back;
		GtkWidget *close;

		/* a thread pane: back to the thread list, close the pane */
		back = gtk_button_new_from_icon_name("go-previous-symbolic");
		gtk_widget_set_tooltip_text(back, "All threads");
		g_signal_connect(back, "clicked", G_CALLBACK(on_thread_back), chat);
		adw_header_bar_pack_start(ADW_HEADER_BAR(header), back);
		close = gtk_button_new_from_icon_name("window-close-symbolic");
		gtk_widget_set_tooltip_text(close, "Close the thread");
		g_signal_connect(close, "clicked", G_CALLBACK(on_thread_close), chat);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), close);
		adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
		adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	}
	else
	{
		/* with two panes or more: close this one (lattice-gtk-tiles.c) */
		chat->pane_close = gtk_button_new_from_icon_name("window-close-symbolic");
		gtk_widget_set_tooltip_text(chat->pane_close, "Close this pane (Ctrl+Shift+W)");
		gtk_widget_add_css_class(chat->pane_close, "flat");
		gtk_widget_set_visible(chat->pane_close, FALSE);
		adw_header_bar_pack_start(ADW_HEADER_BAR(header), chat->pane_close);
		lattice_gtk_call_header_buttons(chat, header);
		chat->threads_button = gtk_button_new_from_icon_name("mail-reply-all-symbolic");
		gtk_widget_set_tooltip_text(chat->threads_button, "Threads");
		gtk_widget_set_visible(chat->threads_button, FALSE);
		g_signal_connect(chat->threads_button, "clicked", G_CALLBACK(on_threads_clicked), chat);
		adw_header_bar_pack_end(ADW_HEADER_BAR(header), chat->threads_button);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(chat->root), header);
	if (!thread)
	{
		adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(chat->root), lattice_gtk_security_banner_new(self));
		adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(chat->root), lattice_gtk_held_banner_new(self));
		adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(chat->root), lattice_gtk_tombstone_banner_new(chat));
	}

	/* a page that is not shown does not make the window wider */
	chat->stack = gtk_stack_new();
	gtk_stack_set_hhomogeneous(GTK_STACK(chat->stack), FALSE);
	if (thread)
	{
		chat->welcome = adw_status_page_new();
		adw_status_page_set_icon_name(ADW_STATUS_PAGE(chat->welcome), "mail-reply-all-symbolic");
		adw_status_page_set_title(ADW_STATUS_PAGE(chat->welcome), "No thread");
	}
	else
	{
		chat->welcome = build_welcome(chat);
		/* the empty page: the dashboard when this pane holds it, else the welcome */
		chat->home_bin = adw_bin_new();
		chat->home_stack = gtk_stack_new();
		gtk_stack_set_hhomogeneous(GTK_STACK(chat->home_stack), FALSE);
		gtk_stack_add_named(GTK_STACK(chat->home_stack), chat->welcome, "welcome");
		gtk_stack_add_named(GTK_STACK(chat->home_stack), chat->home_bin, "home");
		lattice_gtk_chat_update_welcome(chat);
	}
	gtk_stack_add_named(GTK_STACK(chat->stack), chat->home_stack != NULL ? chat->home_stack : chat->welcome, "empty");

	/* the transcript */
	factory = lattice_gtk_timeline_factory_new(chat);
	chat->view = GTK_LIST_VIEW(gtk_list_view_new(NULL, g_object_ref(factory)));
	gtk_widget_add_css_class(GTK_WIDGET(chat->view), "lattice-transcript");
	gtk_list_view_set_single_click_activate(chat->view, FALSE);
	chat->clamp = ADW_CLAMP_SCROLLABLE(adw_clamp_scrollable_new());
	adw_clamp_scrollable_set_child(chat->clamp, GTK_WIDGET(chat->view));
	adw_clamp_scrollable_set_tightening_threshold(chat->clamp, 600);
	chat->scroller = gtk_scrolled_window_new();
	/* never sideways: a long word wraps instead (AGENTS.md, Layout) */
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(chat->scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(chat->scroller), GTK_WIDGET(chat->clamp));
	gtk_widget_set_vexpand(chat->scroller, TRUE);

	/* before value-changed is connected: a finger's step counts at once */
	lattice_gtk_touch_follow_scroll(chat->scroller, on_touch_scroll, chat);
	adj = vadjustment(chat);
	g_signal_connect(adj, "value-changed", G_CALLBACK(on_value_changed), chat);
	g_signal_connect(adj, "notify::upper", G_CALLBACK(on_layout_changed), chat);
	g_signal_connect(adj, "notify::page-size", G_CALLBACK(on_layout_changed), chat);
	scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
	gtk_event_controller_set_propagation_phase(scroll, GTK_PHASE_CAPTURE);
	g_signal_connect(scroll, "scroll", G_CALLBACK(on_user_scroll), chat);
	gtk_widget_add_controller(chat->scroller, scroll);
	/* the wheel: further, gliding (touchpads stay GTK's) */
	lattice_gtk_wheel_attach(self, chat->scroller, on_wheel_glide, chat);
	drag = gtk_gesture_click_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
	g_signal_connect(drag, "pressed", G_CALLBACK(on_scrollbar_pressed), chat);
	g_signal_connect(drag, "released", G_CALLBACK(on_scrollbar_released), chat);
	gtk_widget_add_controller(gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(chat->scroller)),
	                          GTK_EVENT_CONTROLLER(drag));

	/* the pill floats over the transcript, bottom right */
	chat->overlay = gtk_overlay_new();
	gtk_overlay_set_child(GTK_OVERLAY(chat->overlay), chat->scroller);
	chat->pill = gtk_button_new();
	pill_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_box_append(GTK_BOX(pill_box), gtk_image_new_from_icon_name("go-bottom-symbolic"));
	chat->pill_label = gtk_label_new("Jump to latest");
	gtk_box_append(GTK_BOX(pill_box), chat->pill_label);
	gtk_button_set_child(GTK_BUTTON(chat->pill), pill_box);
	gtk_widget_add_css_class(chat->pill, "lattice-jump-pill");
	gtk_widget_add_css_class(chat->pill, "suggested-action");
	gtk_widget_set_halign(chat->pill, GTK_ALIGN_END);
	gtk_widget_set_valign(chat->pill, GTK_ALIGN_END);
	gtk_widget_set_margin_end(chat->pill, 24);
	gtk_widget_set_margin_bottom(chat->pill, 16);
	gtk_widget_set_visible(chat->pill, FALSE);
	g_signal_connect(chat->pill, "clicked", G_CALLBACK(on_pill_clicked), chat);
	gtk_overlay_add_overlay(GTK_OVERLAY(chat->overlay), chat->pill);
	/* the toolbar over the highlighted message */
	lattice_gtk_message_toolbar_init(chat);

	room = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	{
		/* a zero-height strip across the conversation: its "resize" says
		 * how wide the pane is, for ui.chat_width 0 (apply_width()) */
		GtkWidget *strip = gtk_drawing_area_new();

		gtk_widget_set_hexpand(strip, TRUE);
		gtk_widget_set_size_request(strip, -1, 0);
		gtk_widget_set_can_target(strip, FALSE);
		g_signal_connect(strip, "resize", G_CALLBACK(on_resized), chat);
		gtk_box_append(GTK_BOX(room), strip);
	}
	if (!thread)
		gtk_box_append(GTK_BOX(room), lattice_gtk_call_banner_new(chat));
	if (!thread)
		gtk_box_append(GTK_BOX(room), lattice_gtk_pinned_bar_new(chat));
	chat->live_bar = lattice_gtk_live_bar_new(chat);
	gtk_box_append(GTK_BOX(room), chat->live_bar);
	gtk_box_append(GTK_BOX(room), chat->overlay);
	chat->invite_bar = lattice_gtk_invite_bar_new(chat);
	gtk_box_append(GTK_BOX(room), chat->invite_bar);
	gtk_box_append(GTK_BOX(room), lattice_gtk_composer_new(chat));
	/* files and images dropped on the conversation become attachments */
	lattice_gtk_composer_add_drop_target(chat, room);
	gtk_stack_add_named(GTK_STACK(chat->stack), room, "room");
	if (!thread)
		gtk_stack_add_named(GTK_STACK(chat->stack), lattice_gtk_call_view_new(chat), "call");
	gtk_stack_set_visible_child_name(GTK_STACK(chat->stack), "empty");
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(chat->root), chat->stack);

	chat->follow = lattice_follow_new();
	chat->narrow = self->split != NULL && adw_overlay_split_view_get_collapsed(self->split);
	lattice_gtk_composer_set_narrow(chat, composer_is_narrow(chat));
	read_options(chat);
	g_signal_connect(chat->root, "destroy", G_CALLBACK(on_root_destroy), chat);
	chat->root_there = TRUE;
	g_object_weak_ref(G_OBJECT(chat->root), on_root_final, chat);
	return chat;
}

/*
 * lattice_gtk_chat_new:
 *
 * The conversation pane: a header with the room's name, topic and an
 * encryption badge; the transcript (GtkListView in an AdwClampScrollable,
 * ui.chat_width wide, never scrolling sideways) with the jump pill over
 * it; the composer below.
 */
LatticeGtkChat *
lattice_gtk_chat_new(
	LatticeGtkBackend *self
){
	return chat_build(self, FALSE);
}

/*
 * lattice_gtk_chat_new_thread:
 *
 * The same pane for one thread (lattice_gtk_chat_open_thread()): back
 * and close buttons instead of the room's, no security banner.
 */
LatticeGtkChat *
lattice_gtk_chat_new_thread(
	LatticeGtkBackend *self
){
	return chat_build(self, TRUE);
}

/*
 * lattice_gtk_chat_free:
 *
 * Saves the draft and lets go of the room; the widgets belong to the
 * window.  @chat is not to be used afterwards, though what is left of it
 * stays as long as its widget does (on_root_final()).
 */
void
lattice_gtk_chat_free(
	LatticeGtkChat *chat
){
	if (chat == NULL)
		return;
	close_room(chat);
	lattice_gtk_call_view_free(chat);
	if (!chat->widgets_gone)
		lattice_gtk_composer_emoji_stop(chat);
	/* the toolbar may outlive the chat: it must not write here then */
	if (chat->msg_toolbar != NULL)
		g_object_remove_weak_pointer(G_OBJECT(chat->msg_toolbar), (gpointer *)&chat->msg_toolbar);
	chat->msg_toolbar = NULL;
	g_clear_object(&chat->follow);
	g_clear_object(&chat->completion);
	g_clear_object(&chat->completion_items);
	if (chat->spelling_id != 0 && chat->backend->app != NULL)
		g_signal_handler_disconnect(lattice_app_get_config(chat->backend->app), chat->spelling_id);
	chat->spelling_id = 0;
	g_clear_object(&chat->spelling);
	g_clear_object(&chat->buffer);
	g_clear_pointer(&chat->attachments, g_ptr_array_unref);
	g_clear_pointer(&chat->room_placeholder, g_free);
	chat->widgets_gone = TRUE;
	chat->freed = TRUE;
	if (!chat->root_there)
		g_free(chat);
}

/* ── what an action was started for ──────────────────────────────────── */

/**
 * lattice_gtk_pane_showing:
 * @self: the backend
 * @controller: (nullable): a conversation
 *
 * Returns: (transfer none) (nullable): the pane (the threads pane too) that
 *   shows @controller's conversation now, its widgets still there
 */
LatticeGtkChat *
lattice_gtk_pane_showing(
	LatticeGtkBackend     *self,
	LatticeChatController *controller
){
	LatticeGtkChat *chat;
	guint i;

	if (controller == NULL || self->closing)
		return NULL;
	for (i = 0; self->panes != NULL && i < self->panes->len; i++)
	{
		chat = g_ptr_array_index(self->panes, i);
		if (chat->controller == controller && !chat->widgets_gone)
			return chat;
	}
	chat = lattice_gtk_threads_get_pane(self);
	return chat != NULL && chat->controller == controller && !chat->widgets_gone ? chat : NULL;
}

/**
 * lattice_gtk_target_new: (skip)
 * @chat: a pane with a room open
 *
 * What a dialog, a chooser or anything else that is answered later keeps
 * instead of @chat: the conversation @chat shows now.
 *
 * Returns: (transfer full): free with lattice_gtk_target_free()
 */
LatticeGtkTarget *
lattice_gtk_target_new(
	LatticeGtkChat *chat
){
	LatticeGtkTarget *target = g_new0(LatticeGtkTarget, 1);
	LatticeApp *app = chat->backend->app;

	target->backend = g_object_ref(chat->backend);
	target->controller = chat->controller != NULL ? g_object_ref(chat->controller) : NULL;
	target->demo = lattice_app_get_demo(app);
	g_weak_ref_init(&target->account, target->demo ? NULL : lattice_app_get_active_account(app));
	return target;
}

/**
 * lattice_gtk_target_copy: (skip)
 * @target: a target
 *
 * Returns: (transfer full): another one for the same conversation
 */
LatticeGtkTarget *
lattice_gtk_target_copy(
	LatticeGtkTarget *target
){
	LatticeGtkTarget *copy = g_new0(LatticeGtkTarget, 1);
	g_autoptr(GObject) account = g_weak_ref_get(&target->account);

	copy->backend = g_object_ref(target->backend);
	copy->controller = target->controller != NULL ? g_object_ref(target->controller) : NULL;
	copy->demo = target->demo;
	g_weak_ref_init(&copy->account, account);
	return copy;
}

void
lattice_gtk_target_free(
	LatticeGtkTarget *target
){
	if (target == NULL)
		return;
	g_weak_ref_clear(&target->account);
	g_clear_object(&target->controller);
	g_object_unref(target->backend);
	g_free(target);
}

/**
 * lattice_gtk_target_toast: (skip)
 * @target: a target
 * @text: what to say
 *
 * A toast, while there is a window to show it.
 */
void
lattice_gtk_target_toast(
	LatticeGtkTarget *target,
	const gchar      *text
){
	if (target->backend->window != NULL && !target->backend->closing)
		lattice_gtk_toast(target->backend, text);
}

/**
 * lattice_gtk_target_check: (skip)
 * @target: a target
 *
 * Whether the conversation can still be acted on.  Its account may have
 * been signed out meanwhile: what would be sent then goes nowhere, so the
 * user is told instead.
 *
 * Returns: %TRUE when target->controller may be used
 */
gboolean
lattice_gtk_target_check(
	LatticeGtkTarget *target
){
	LatticeApp *app = target->backend->app;
	g_autoptr(LatticeAccount) account = NULL;

	if (app == NULL || target->backend->closing || target->controller == NULL)
		return FALSE;
	if (target->demo)
		return lattice_app_get_demo(app);
	account = g_weak_ref_get(&target->account);
	if (account != NULL && lattice_account_get_user_id(account) != NULL &&
	    lattice_account_manager_lookup(lattice_app_get_accounts(app), lattice_account_get_user_id(account)) == account)
		return TRUE;
	lattice_gtk_target_toast(target, "Not done: the account it was for is signed out");
	return FALSE;
}

/**
 * lattice_gtk_target_get_pane: (skip)
 * @target: a target
 *
 * Returns: (transfer none) (nullable): the pane that shows the conversation
 *   now, if one does
 */
LatticeGtkChat *
lattice_gtk_target_get_pane(
	LatticeGtkTarget *target
){
	return target->backend->app != NULL ? lattice_gtk_pane_showing(target->backend, target->controller) : NULL;
}
