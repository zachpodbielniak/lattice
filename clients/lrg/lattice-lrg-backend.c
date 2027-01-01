/* lattice-lrg-backend.c - the libregnum frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `lattice --lrg`: the client drawn on the graphics card, over a moving
 * scene.  This file is the LatticeBackend: it builds the parts, opens
 * rooms, and takes everything down in order.  See lattice-lrg-private.h for
 * which file does what.
 *
 * Headless runs (tools/lattice-headless.sh) are scripted through the same
 * variables as the GTK frontend's:
 *
 *   LATTICE_SCREENSHOT=/x.png       draw, save the window, quit
 *   LATTICE_SCREENSHOT_SIZE=WxH     the window's size
 *   LATTICE_SCREENSHOT_WAIT_MS=N    how long to settle first (1500)
 *   LATTICE_SCREENSHOT_ROOM=ID      open this room first
 *   LATTICE_SCREENSHOT_LOGIN=1      show the sign-in page
 *   LATTICE_GUI_SMOKE=1             keep the session's secrets in memory
 *   LATTICE_GUI_SMOKE_KEYS='...'    what to do, see lattice-lrg-script.c
 *
 * They do nothing without LATTICE_SCREENSHOT.
 */

#include "lattice-lrg-private.h"
#include "../clients.h"

#include <string.h>

G_DEFINE_FINAL_TYPE(LatticeLrgBackend, lattice_lrg_backend, LATTICE_TYPE_BACKEND)

/* How long a passing message stays */
#define STATUS_SECONDS (5)

/* ── messages ─────────────────────────────────────────────────────────── */

static gboolean
on_status_over(
	gpointer user_data
){
	lattice_lrg_wake(user_data);
	return G_SOURCE_REMOVE;
}

/* A passing line at the bottom of the window. */
void
lattice_lrg_set_status(
	LatticeLrgBackend *self,
	const gchar       *text
){
	g_free(self->status);
	self->status = text != NULL ? g_utf8_make_valid(text, -1) : NULL;
	self->status_until = g_get_monotonic_time() + STATUS_SECONDS * G_USEC_PER_SEC;
	g_timeout_add_full(G_PRIORITY_DEFAULT, STATUS_SECONDS * 1000 + 50, on_status_over, g_object_ref(self), g_object_unref);
	lattice_lrg_wake(self);
}

static void
on_uri_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)source;
	if (!g_app_info_launch_default_for_uri_finish(result, &error))
		lattice_lrg_set_status(user_data, error->message);
	g_object_unref(user_data);
}

/*
 * lattice_lrg_open_uri:
 *
 * Opens a link the user clicked, in the desktop's program for it.  Links
 * come from messages: only the web and mail are opened, never file: or
 * anything that would start something here.
 */
void
lattice_lrg_open_uri(
	LatticeLrgBackend *self,
	const gchar       *uri
){
	static const gchar *schemes[] = { "https", "http", "mailto" };
	g_autofree gchar *scheme = uri != NULL ? g_uri_parse_scheme(uri) : NULL;
	guint i;

	for (i = 0; scheme != NULL && i < G_N_ELEMENTS(schemes); i++)
		if (g_ascii_strcasecmp(scheme, schemes[i]) == 0)
		{
			/* without a window (a test) nobody is there to read it */
			if (!self->has_window)
				return;
			g_app_info_launch_default_for_uri_async(uri, NULL, NULL, on_uri_opened, g_object_ref(self));
			return;
		}
	lattice_lrg_set_status(self, "This link does not lead to a web page; it was not opened");
}

/* ── rooms ────────────────────────────────────────────────────────────── */

static gboolean
is_invitation(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, room_id);

	return item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) != 0;
}

/* /space: the room list shows one space's rooms, by its name or id; "all" for every room. */
static void
choose_space(
	LatticeLrgBackend *self,
	const gchar       *argument
){
	g_autoptr(GListModel) spaces = lattice_room_list_model_list_spaces(self->rooms);
	g_autofree gchar *want = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	guint i;

	if (*want == '\0' || g_ascii_strcasecmp(want, "all") == 0)
	{
		lattice_room_list_model_set_space(self->rooms, NULL);
		lattice_lrg_wake(self);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(spaces, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), want) == 0 ||
		    g_ascii_strcasecmp(lattice_room_list_item_get_name(item), want) == 0)
		{
			lattice_room_list_model_set_space(self->rooms, lattice_room_list_item_get_room_id(item));
			lattice_lrg_wake(self);
			return;
		}
	}
	lattice_lrg_set_status(self, "No space of that name");
}

/* Slash commands that are the frontend's to run. */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	/* what has a command of its own here */
	static const struct { const gchar *name; const gchar *command; } pages[] = {
		{ "directory", "room-directory" }, { "plugins", "plugins" }, { "pushers", "push-gateways" }, { "export", "export-room" }
	};
	LatticeLrgBackend *self = user_data;
	guint i;

	if (lattice_lrg_call_command(self, lattice_chat_controller_get_room_id(controller), command, argument))
		return TRUE;
	if (strcmp(command, "lock") == 0)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_app_lock_lock(lattice_app_get_app_lock(self->app), &error))
			lattice_lrg_set_status(self, error->message);
		return TRUE;
	}
	if (strcmp(command, "lockpin") == 0)
	{
		lattice_lrg_open_page(self, LRG_PAGE_PIN);
		return TRUE;
	}
	if (strcmp(command, "acl") == 0 || strcmp(command, "restricted") == 0 || strcmp(command, "upgrade") == 0)
	{
		lattice_lrg_open_room_page(self, NULL, "moderation");
		return TRUE;
	}
	if (strcmp(command, "preview") == 0)
	{
		lattice_lrg_open_preview(self, argument);
		return TRUE;
	}
	if (strcmp(command, "space") == 0)
	{
		choose_space(self, argument);
		return TRUE;
	}
	for (i = 0; i < G_N_ELEMENTS(pages); i++)
		if (strcmp(command, pages[i].name) == 0)
		{
			g_autofree gchar *line = g_strconcat(pages[i].command, " ", argument, NULL);

			(void)lattice_commands_run(self->commands, g_strchomp(line));
			return TRUE;
		}
	if (strcmp(command, "threads") == 0)
	{
		lattice_lrg_show_threads(self);
		return TRUE;
	}
	if (strcmp(command, "voice") == 0)
	{
		lattice_lrg_voice_record(self, NULL);
		return TRUE;
	}
	if (strcmp(command, "sticker") == 0 && (argument == NULL || *argument == '\0'))
	{
		lattice_lrg_open_picker(self, LATTICE_LRG_PICK_STICKER, NULL);
		return TRUE;
	}
	if (lattice_commands_run_slash(self->commands, command, argument))
		return TRUE;
	return FALSE;
}

/* Leaves the open room: its draft is kept, its signals are let go. */
void
lattice_lrg_pane_leave(
	LatticeLrgPane    *pane
){
	LatticeLrgBackend *self = pane->self;
	if (pane->room_id != NULL)
		lattice_app_set_typing(self->app, pane->room_id, FALSE);
	lattice_lrg_composer_save_draft(pane);
	if (pane->timeline != NULL)
		g_clear_signal_handler(&pane->timeline_changed_id, pane->timeline);
	if (pane->controller != NULL)
		g_signal_handlers_disconnect_by_func(pane->controller, on_room_command, self);
	/* a recording for another pane goes on, in sight */
	if (self->panes->len < 2 || lattice_lrg_voice_is_recording(pane) || !lattice_lrg_voice_is_busy(self))
		lattice_lrg_voice_leave(self);
	g_clear_object(&pane->timeline);
	g_clear_object(&pane->controller);
	lattice_lrg_timeline_forget_members(pane);
	g_clear_pointer(&pane->room_id, g_free);
	g_clear_pointer(&pane->thread_root, g_free);
	g_clear_pointer(&pane->cursor_id, g_free);
	lattice_lrg_close_menu(self);
	lattice_lrg_close_viewer(self);
	lattice_lrg_close_theatre(self);
	lattice_lrg_close_picker(self);
	lattice_lrg_close_forms(self);
}

/* How long a room that was joined, made or asked for is waited for: after
 * that the user is doing something else, and it would come as a surprise. */
#define PENDING_US (2 * 60 * G_USEC_PER_SEC)

static void
forget_pending(
	LatticeLrgBackend *self
){
	g_clear_pointer(&self->pending_room, g_free);
	g_clear_pointer(&self->pending_account, g_free);
}

/*
 * lattice_lrg_wait_for_room:
 * @account_id: whose room it is, or NULL for the account that is shown
 *
 * Opens @room_id as soon as the room list has it, unless the user opens
 * another room or changes the account first, or it takes too long.
 */
void
lattice_lrg_wait_for_room(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *account_id
){
	LatticeAccount *active = lattice_app_get_active_account(self->app);
	g_autofree gchar *room = g_strdup(room_id);
	g_autofree gchar *account = g_strdup(account_id != NULL ? account_id : active != NULL ? lattice_account_get_user_id(active) : NULL);

	forget_pending(self);
	self->pending_room = g_steal_pointer(&room);
	self->pending_account = g_steal_pointer(&account);
	self->pending_since = g_get_monotonic_time();
}

static void
open_view(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	g_autofree gchar *room = g_strdup(room_id);
	g_autofree gchar *root = g_strdup(root_id);
	LatticeTimelineModel *timeline = NULL;
	LatticeChatController *controller = NULL;

	/* the user went somewhere: what was waited for does not take them away again */
	if (room != NULL)
		forget_pending(self);
	if (g_strcmp0(room, self->pane->room_id) == 0 && g_strcmp0(root, self->pane->thread_root) == 0)
		return;
	/* it is open in another pane: there */
	if (lattice_lrg_pane_showing(self, room, root) != NULL)
	{
		lattice_lrg_pane_focus(lattice_lrg_pane_showing(self, room, root));
		return;
	}
	/* one is not in a room one was invited to: there is nothing to show but the invitation */
	if (room != NULL && self->rooms != NULL && is_invitation(self, room))
	{
		lattice_lrg_open_invitation(self, room);
		return;
	}
	lattice_lrg_pane_leave(self->pane);
	if (room != NULL)
	{
		timeline = root != NULL ? lattice_app_get_thread_timeline(self->app, room, root)
		           : lattice_app_get_timeline(self->app, room);
		controller = timeline == NULL ? NULL : root != NULL ? lattice_app_get_thread_controller(self->app, room, root)
		             : lattice_app_get_chat_controller(self->app, room);
	}
	if (controller != NULL)
	{
		self->pane->room_id = g_strdup(room);
		self->pane->thread_root = g_strdup(root);
		self->pane->timeline = g_object_ref(timeline);
		self->pane->controller = g_object_ref(controller);
		g_signal_connect(controller, "room-command", G_CALLBACK(on_room_command), self);
	}
	/* what a command is about, also when a click runs it */
	if (self->commands != NULL)
		lattice_commands_set_room_id(self->commands, self->pane->room_id);
	lattice_lrg_banner_room_changed(self->pane);
	lattice_lrg_call_room_changed(self->pane);
	lattice_lrg_timeline_rebind(self->pane);
	lattice_lrg_composer_room_changed(self->pane);
	lattice_lrg_media_trim(self);
	/* nothing on screen: the daemon may notify of that room again */
	if (controller == NULL)
	{
		lattice_app_open_room(self->app, NULL);
		/* nor does its entry, which is hidden now, keep the keyboard */
		if (lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->pane->entry))
			lrg_canvas_set_focused_widget(self->canvas, NULL);
	}
	if (controller != NULL)
	{
		if (root != NULL)
		{
			/* the room itself is not on this screen any more */
			lattice_app_mark_thread_read(self->app, room, root);
			lattice_lrg_tell_shown(self);
		}
		else if (!lattice_lrg_is_locked(self))
		{
			self->room_untold = FALSE;
			lattice_app_open_room(self->app, room);
		}
		else
			self->room_untold = TRUE;
		lattice_lrg_sidebar_reveal(self);
		if (!lattice_keymap_is_modal(self->keymap) && !lattice_lrg_is_covered(self))
			lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
	}
	lattice_lrg_shell_relayout(self);
}

/*
 * lattice_lrg_set_focused:
 *
 * Somebody came to the window or left it.  Presence follows, notifications
 * do (the daemon's, or this client's own when it runs alone), and what
 * arrived meanwhile is seen now.
 */
void
lattice_lrg_set_focused(
	LatticeLrgBackend *self,
	gboolean           focused
){
	self->focused = focused;
	lattice_app_set_user_active(self->app, focused);
	/* a room that came to the front while nobody looked */
	if (focused && self->room_untold && !lattice_lrg_is_locked(self))
		lattice_lrg_tell_shown(self);
	lattice_lrg_timeline_seen(self->pane);
	lattice_lrg_wake(self);
}

/* Whether somebody is looking at @room_id; nobody does with the window in
 * the tray, although it had the keyboard until this turn of the loop. */
gboolean
lattice_lrg_shows_room(
	LatticeLrgPane    *pane,
	const gchar       *room_id
){
	LatticeLrgBackend *self = pane->self;
	return self->focused && !self->hidden && !lattice_lrg_is_locked(self) && room_id != NULL && g_strcmp0(pane->room_id, room_id) == 0;
}

/* Shows a room; NULL closes the one that is open. */
void
lattice_lrg_open_room(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	open_view(self, room_id, NULL);
}

void
lattice_lrg_open_thread(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	if (room_id == NULL || root_id == NULL)
		return;
	if (lattice_app_get_thread_timeline(self->app, room_id, root_id) == NULL)
	{
		lattice_lrg_set_status(self, "That message cannot start a thread");
		return;
	}
	open_view(self, room_id, root_id);
}

/* A message is loaded now: to its row, which lights up. */
static void
show_row(
	LatticeLrgPane    *pane,
	const gchar       *event_id,
	guint              position
){
	LatticeLrgBackend *self = pane->self;
	/* one that is made on the way there lights up when it is */
	g_clear_pointer(&pane->reveal_id, g_free);
	if (!lattice_lrg_timeline_light(pane, position))
		pane->reveal_id = g_strdup(event_id);
	lrg_flow_list_scroll_to(pane->timeline_list, position, 0.4f, TRUE);
	lattice_lrg_wake(self);
}

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *room_id;
	gchar             *event_id;
} Reveal;

static void
on_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Reveal *r = user_data;
	LatticeLrgBackend *self = r->self;
	g_autoptr(GError) error = NULL;
	LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_showing(self, r->room_id, NULL) : NULL;
	guint position = 0;
	gboolean loaded = lattice_app_reveal_event_finish(LATTICE_APP(source), result, &error) >= 0;

	/* closed, or somewhere else by now: nobody waits for it */
	if (pane != NULL)
	{
		if (loaded && lattice_timeline_model_lookup(pane->timeline, r->event_id, &position) != NULL)
			show_row(pane, r->event_id, position);
		else
			lattice_lrg_set_status(self, error != NULL ? error->message : "That message could not be found");
	}
	g_object_unref(r->self);
	g_free(r->room_id);
	g_free(r->event_id);
	g_free(r);
}

/* Goes to a message, loading the history it is in when that is needed. */
void
lattice_lrg_reveal_event(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *id
){
	/* a pin's or a widget's, and those may go with what is closed here */
	g_autofree gchar *event_id = g_strdup(id);
	guint position = 0;
	Reveal *r;

	if (room_id != NULL && g_strcmp0(room_id, self->pane->room_id) != 0)
		lattice_lrg_open_room(self, room_id);
	if (self->pane->timeline == NULL || event_id == NULL)
		return;
	if (lattice_timeline_model_lookup(self->pane->timeline, event_id, &position) != NULL)
	{
		show_row(self->pane, event_id, position);
		return;
	}
	/* not in the thread that is open: in its room */
	if (self->pane->thread_root != NULL)
	{
		if (!lattice_lrg_leave_thread(self) || self->pane->timeline == NULL || self->pane->thread_root != NULL)
			return;
		if (lattice_timeline_model_lookup(self->pane->timeline, event_id, &position) != NULL)
		{
			show_row(self->pane, event_id, position);
			return;
		}
	}
	lattice_lrg_set_status(self, "Loading older messages\xe2\x80\xa6");
	r = g_new0(Reveal, 1);
	r->self = g_object_ref(self);
	r->room_id = g_strdup(self->pane->room_id);
	r->event_id = g_strdup(event_id);
	lattice_app_reveal_event_async(self->app, self->pane->room_id, event_id, 0, NULL, on_revealed, r);
}

static void apply_start_page(LatticeLrgBackend *self);

/* Closes the conversations of rooms one is not in any more: left here or
 * elsewhere, or thrown out.  A list with no room at all is an account that is
 * not there yet (the daemon starting again), not one that left them all. */
static void
drop_gone(
	LatticeLrgBackend *self
){
	guint i;

	if (lattice_room_list_model_get_n_rooms(self->rooms) == 0)
		return;
	for (i = self->panes->len; i > 0; i--)
	{
		LatticeLrgPane *pane = g_ptr_array_index(self->panes, i - 1);

		if (pane->room_id != NULL && lattice_room_list_model_lookup(self->rooms, pane->room_id) == NULL)
			lattice_lrg_pane_close(pane);
	}
}

/* Rooms came, went or changed: open the one waited for, or the first. */
static void
on_rooms_changed(
	GListModel *rooms,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgBackend *self = user_data;

	(void)rooms;
	(void)position;
	(void)removed;
	(void)added;
	if (self->pending_room != NULL && g_get_monotonic_time() - self->pending_since > PENDING_US)
		forget_pending(self);
	/* accepted, but still an invitation until the server says otherwise */
	if (self->pending_room != NULL && lattice_room_list_model_lookup(self->rooms, self->pending_room) != NULL &&
	    !is_invitation(self, self->pending_room))
	{
		g_autofree gchar *room = g_steal_pointer(&self->pending_room);

		lattice_lrg_open_room(self, room);
	}
	drop_gone(self);
	/* after signing in the rooms come with the first sync */
	apply_start_page(self);
	lattice_lrg_wake(self);
}

/* The first room, when the settings ask for one at the start. */
static void
apply_start_page(
	LatticeLrgBackend *self
){
	const gchar *asked = self->shot_path != NULL ? g_getenv("LATTICE_SCREENSHOT_ROOM") : NULL;
	g_autofree gchar *start = lattice_config_get_string(self->config, "ui.start_page");
	g_autofree gchar *room = NULL;

	if (self->started || lattice_lrg_is_locked(self) || g_list_model_get_n_items(G_LIST_MODEL(self->sidebar)) == 0)
		return;
	if (asked != NULL && *asked != '\0' && lattice_room_list_model_lookup(self->rooms, asked) == NULL)
		return;
	self->started = TRUE;
	if (asked != NULL)
		lattice_lrg_open_room(self, *asked != '\0' ? asked : NULL);
	else if (g_strcmp0(start, "first-room") == 0 || lattice_app_get_demo(self->app))
	{
		/* nobody chose this one: a room the window was opened for still comes */
		g_autofree gchar *waited = g_steal_pointer(&self->pending_room);
		g_autofree gchar *whose = g_steal_pointer(&self->pending_account);

		/* an invitation is not a room to start in */
		do
		{
			g_autofree gchar *next = g_strdup(lattice_lrg_sidebar_model_step(self->sidebar, room, 1));
			LatticeRoomListItem *item;

			if (next == NULL || g_strcmp0(next, room) == 0)
				break;
			g_free(room);
			room = g_steal_pointer(&next);
			item = lattice_room_list_model_lookup(self->rooms, room);
			if (item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) == 0)
				break;
		}
		while (TRUE);
		lattice_lrg_open_room(self, room);
		self->pending_room = g_steal_pointer(&waited);
		self->pending_account = g_steal_pointer(&whose);
	}
}

/* Another account's rooms (LatticeApp::rooms-changed), or the first ones. */
static void
rebind_rooms(
	LatticeLrgBackend *self
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	LatticeAccount *active = lattice_app_get_active_account(self->app);

	/* a room of another account than the one that is shown now */
	if (self->pending_account != NULL && active != NULL &&
	    g_strcmp0(lattice_account_get_user_id(active), self->pending_account) != 0)
		forget_pending(self);

	if (rooms != self->rooms)
	{
		if (self->rooms != NULL)
		{
			/* the pages are about the other account, with a room open or without */
			lattice_lrg_panes_close_others(self);
			lattice_lrg_open_room(self, NULL);
			lattice_lrg_close_forms(self);
			g_signal_handlers_disconnect_by_data(self->rooms, self);
			lattice_lrg_media_clear(self);
		}
		g_set_object(&self->rooms, rooms);
		g_signal_connect_after(rooms, "items-changed", G_CALLBACK(on_rooms_changed), self);
		lattice_lrg_sidebar_rebind(self);
	}
	drop_gone(self);
	lattice_lrg_security_follow(self);
	apply_start_page(self);
	lattice_lrg_wake(self);
}

/* ── start and stop ───────────────────────────────────────────────────── */

static void
on_locked(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_lrg_lock_changed(user_data);
	/* it was locked from the start: the first room waits for this */
	apply_start_page(user_data);
	lattice_lrg_shell_relayout(user_data);
}

static void
on_theme(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_lrg_look_refresh(user_data);
}

static void
on_plugin_show(
	LatticeApp  *app,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	(void)app;
	lattice_lrg_show_text(user_data, title, text);
}

static void
on_plugin_media_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	(void)app;
	lattice_lrg_open_media_picker(user_data, picker);
}

/* What was written in an earlier run is known now. */
static void
on_drafts_loaded(
	LatticeLrgBackend *self
){
	if (self->canvas != NULL)
		lattice_lrg_panes_foreach(self, lattice_lrg_composer_drafts_loaded);
}

/*
 * lattice_lrg_setup:
 *
 * Builds the interface on a fresh canvas and connects it to @app.  Works
 * without a window too: that is how the tests lay out the real client.
 */
void
lattice_lrg_setup(
	LatticeLrgBackend *self,
	LatticeApp        *app
){
	self->app = app;
	self->config = lattice_app_get_config(app);
	self->scale = 1.0f;
	self->pane->seen_reactions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	lattice_lrg_attach_init(self);
	lattice_lrg_media_clear(self);
	self->canvas = lrg_canvas_new();
	lrg_canvas_set_paint_background(self->canvas, FALSE);
	lrg_canvas_set_navigation_enabled(self->canvas, FALSE);
	g_set_object(&self->rooms, lattice_app_get_rooms(app));
	lattice_lrg_look_init(self);

	/* the shell needs a sidebar to measure, the sidebar the shell's panel */
	lattice_lrg_shell_build(self);
	lattice_lrg_keys_init(self);
	lattice_lrg_settings_watch(self);
	lattice_lrg_shell_add_veil(self);
	lattice_lrg_open_page(self, LRG_PAGE_NONE);
	lattice_lrg_call_build(self);
	lrg_container_add_child(LRG_CONTAINER(self->canvas), LRG_WIDGET(self->shell));
	g_clear_object(&self->rooms);

	g_signal_connect_swapped(app, "rooms-changed", G_CALLBACK(rebind_rooms), self);
	g_signal_connect(app, "notify::theme", G_CALLBACK(on_theme), self);
	g_signal_connect(app, "plugin-show", G_CALLBACK(on_plugin_show), self);
	g_signal_connect(app, "plugin-media-picker", G_CALLBACK(on_plugin_media_picker), self);
	g_signal_connect(lattice_app_get_app_lock(app), "notify::locked", G_CALLBACK(on_locked), self);
	rebind_rooms(self);
	lattice_lrg_accounts_start(self);
	if (lattice_lrg_is_locked(self))
		lattice_lrg_lock_changed(self);
	else if (self->shot_path != NULL && g_getenv("LATTICE_SCREENSHOT_LOGIN") != NULL)
		lattice_lrg_open_page(self, LRG_PAGE_LOGIN);
	lattice_lrg_shell_relayout(self);
	if (self->shot_path != NULL && lattice_app_get_demo(app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "1") == 0)
	{
		lattice_app_open_demo_media_picker(app, LATTICE_DEMO_ROOM_ID);
	}
	else if (self->shot_path != NULL && lattice_app_get_demo(app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "cards") == 0)
		lattice_app_open_demo_choices(app, LATTICE_DEMO_ROOM_ID);

	/* what needs the disk, once there is something to look at */
	lattice_lrg_look_load_scenes(self);
	lattice_lrg_look_watch_scenes(self);
	lattice_plugin_manager_load_all_async(lattice_app_get_plugins(app), NULL, NULL, NULL);
	g_signal_connect_object(lattice_app_get_drafts(app), "notify::loaded", G_CALLBACK(on_drafts_loaded), self, G_CONNECT_SWAPPED);
	lattice_app_preload(app);
}

/* Takes it all down; textures go while the window is still there. */
void
lattice_lrg_teardown(
	LatticeLrgBackend *self
){
	lattice_lrg_info_clear(self);
	lattice_lrg_dashboard_clear(self);
	lattice_lrg_panes_close_others(self);
	lattice_lrg_call_stop(self);
	lattice_lrg_video_clear(self);
	lattice_lrg_pane_leave(self->pane);
	lattice_lrg_banner_room_changed(self->pane);
	lattice_lrg_call_room_changed(self->pane);
	lattice_lrg_security_stop(self);
	lattice_lrg_dialog_clear(self);
	lattice_lrg_voice_clear(self);
	lattice_lrg_accounts_stop(self);
	g_signal_handlers_disconnect_by_data(lattice_app_get_app_lock(self->app), self);
	g_signal_handlers_disconnect_by_data(self->config, self);
	if (self->rooms != NULL)
		g_signal_handlers_disconnect_by_data(self->rooms, self);
	(void)g_cancellable_cancel(self->media_cancel);
	if (self->canvas != NULL)
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_keys_clear(self);
	lattice_lrg_close_menu(self);
	lattice_lrg_drag_cancel(self);
	g_clear_pointer(&self->tip, g_free);
	g_clear_pointer(&self->tip_next, g_free);
	g_clear_pointer(&self->shares_layout, g_free);
	g_clear_object(&self->spell);
	g_clear_object(&self->shell);
	g_clear_object(&self->canvas);
	lattice_lrg_pane_clear(self->pane);
	self->rail = self->side = self->tiles = NULL;
	self->menu_view = self->form_view = self->picker_view = self->viewer_view = self->minibuffer_view = self->veil = self->page_view = NULL;
	self->call_card = self->video_view = self->frame_view = NULL;
	self->room_list = NULL;
	self->room_filter = NULL;
	self->picker_entry = NULL;
	self->form_search = self->form_editor = NULL;
	self->form_area = NULL;
	g_clear_pointer(&self->forms, g_ptr_array_unref);
	g_clear_object(&self->scene_draft);
	self->page = LRG_PAGE_NONE;
	g_clear_object(&self->sidebar);
	g_clear_object(&self->rooms);
	g_clear_object(&self->unverified_for);
	g_clear_pointer(&self->unverified_key, g_free);
	g_clear_object(&self->unverified_sticker);
	g_clear_pointer(&self->ending_poll, g_free);
	g_clear_object(&self->media_cancel);
	g_clear_pointer(&self->textures, g_hash_table_unref);
	g_clear_pointer(&self->animations, g_hash_table_unref);
	g_clear_pointer(&self->frames, g_hash_table_unref);
	forget_pending(self);
	g_clear_pointer(&self->login_address, g_free);
	g_clear_pointer(&self->status, g_free);
	lattice_lrg_look_clear(self);
	self->app = NULL;
	self->config = NULL;
}

/*
 * lattice_lrg_finish:
 *
 * After the window closed: what still writes or reads private files comes
 * to its end (a recording being stopped, a sound being written, a pasted
 * picture being uploaded), so that they can be wiped.  Six seconds at most.
 * A call being left has three: the server is told that the user is gone.
 */
void
lattice_lrg_finish(
	LatticeLrgBackend *self
){
	gint64 now = g_get_monotonic_time();
	gint64 until = now + 6 * G_USEC_PER_SEC;
	gint64 left_until = now + 3 * G_USEC_PER_SEC;

	while (((self->cleanups > 0 || lattice_lrg_attach_is_busy(self) || lattice_lrg_voice_is_busy(self)) &&
	        g_get_monotonic_time() < until) || (self->leaving > 0 && g_get_monotonic_time() < left_until))
	{
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(2000);
	}
	lattice_lrg_attach_clear(self);
}

/* ── the backend's face to the library ────────────────────────────────── */

static const gchar *
lrg_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "libregnum";
}

static const gchar * const *
lrg_get_aliases(
	LatticeBackend *backend
){
	static const gchar * const aliases[] = { "lrg", NULL };

	(void)backend;
	return aliases;
}

static const gchar *
lrg_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "drawn on the graphics card (libregnum)";
}

/* Asked at every start, so it only looks for a display. */
static gboolean
lrg_is_available(
	LatticeBackend  *backend,
	GError         **error
){
	const gchar *wayland = g_getenv("WAYLAND_DISPLAY");
	const gchar *x11 = g_getenv("DISPLAY");

	(void)backend;
	if ((wayland != NULL && *wayland != '\0') || (x11 != NULL && *x11 != '\0'))
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "no display ($WAYLAND_DISPLAY or $DISPLAY)");
	return FALSE;
}

/* Only when asked for: never what a missing display falls back to. */
static gboolean
lrg_get_explicit_only(
	LatticeBackend *backend
){
	(void)backend;
	return TRUE;
}

static gint
lrg_run(
	LatticeBackend *backend,
	LatticeApp     *app,
	gint            argc,
	gchar         **argv
){
	LatticeLrgBackend *self = LATTICE_LRG_BACKEND(backend);

	(void)argc;
	(void)argv;
	self->app = app;
	self->config = lattice_app_get_config(app);
	self->quit = FALSE;
	return lattice_lrg_surface_run(self);
}

static void
lattice_lrg_backend_finalize(
	GObject *object
){
	lattice_lrg_panes_finalize(LATTICE_LRG_BACKEND(object));
	G_OBJECT_CLASS(lattice_lrg_backend_parent_class)->finalize(object);
}

static void
lattice_lrg_backend_class_init(
	LatticeLrgBackendClass *klass
){
	LatticeBackendClass *backend_class = LATTICE_BACKEND_CLASS(klass);

	G_OBJECT_CLASS(klass)->finalize = lattice_lrg_backend_finalize;
	backend_class->get_name = lrg_get_name;
	backend_class->get_aliases = lrg_get_aliases;
	backend_class->get_description = lrg_get_description;
	backend_class->is_available = lrg_is_available;
	backend_class->get_explicit_only = lrg_get_explicit_only;
	backend_class->run = lrg_run;
}

static void
lattice_lrg_backend_init(
	LatticeLrgBackend *self
){
	lattice_lrg_panes_init(self);
}

/* Returns: (transfer full): the libregnum frontend */
LatticeBackend *
lattice_lrg_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_LRG_BACKEND, NULL);
}
