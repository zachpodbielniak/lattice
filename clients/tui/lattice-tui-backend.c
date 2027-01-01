/* lattice-tui-backend.c - the terminal (ncursesw) frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only, like the GTK backend: it draws what LatticeApp holds
 * and calls liblattice to act.  Colours come from the same LatticeTheme
 * the GTK backend uses, read as RGB: on a terminal that can redefine
 * colours they are installed exactly, elsewhere they are mapped to the
 * nearest entry of the xterm 256-colour cube.
 *
 * Layout:
 *
 *   ┌ rooms (ui.tui.room_list_width) ┐ header: room — topic   encrypted
 *   │ lattice                  demo  │ transcript …
 *   │ / filter rooms                 │
 *   │ ▌Lattice Dev          18:03    │
 *   │ ▌You: Pushing the s…   2       │ ↳ reply / ✎ edit banner
 *   │                                │ ❯ composer
 *   status: account │ sync │ room │ theme │ MODE │ ? help
 *
 * The loop is a GMainLoop (the demo's pretend server and future sync run
 * on it) with stdin as a source; input is read with get_wch() so UTF-8
 * arrives as characters.  Model changes queue one redraw on idle.
 *
 * Keys follow ui.tui.keymap (vi: normal and insert modes; emacs: always
 * typing) and are listed by "?" (lattice_tui_help_lines below).
 */

#include "lattice-tui-private.h"

#include <fcntl.h>
#include <glib-unix.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include "../clients.h"

/* First colour slot we redefine, above the 16 the user's terminal owns. */
#define COLOR_BASE (16)
#define COLOR_SLOTS (40)

G_DEFINE_FINAL_TYPE(LatticeTuiBackend, lattice_tui_backend, LATTICE_TYPE_BACKEND)

/* ── colours ─────────────────────────────────────────────────────────── */

/*
 * nearest_256:
 *
 * Maps an RGB colour to the closest xterm-256 cube or grey-ramp index.
 */
static gshort
nearest_256(
	guint8 r,
	guint8 g,
	guint8 b
){
	static const guint8 steps[6] = { 0, 95, 135, 175, 215, 255 };
	gint ri;
	gint gi;
	gint bi;
	gint grey;
	gint grey_level;
	glong cube_d;
	glong grey_d;

	ri = (r < 48) ? 0 : (r < 115) ? 1 : (r - 35) / 40;
	gi = (g < 48) ? 0 : (g < 115) ? 1 : (g - 35) / 40;
	bi = (b < 48) ? 0 : (b < 115) ? 1 : (b - 35) / 40;
	cube_d = (glong)(r - steps[ri]) * (r - steps[ri]) + (glong)(g - steps[gi]) * (g - steps[gi]) +
	         (glong)(b - steps[bi]) * (b - steps[bi]);
	grey = (r + g + b) / 3;
	grey_level = (grey > 238) ? 23 : (grey < 8) ? 0 : (grey - 8) / 10;
	grey = 8 + grey_level * 10;
	grey_d = (glong)(r - grey) * (r - grey) + (glong)(g - grey) * (g - grey) + (glong)(b - grey) * (b - grey);
	if (grey_d < cube_d)
		return (gshort)(232 + grey_level);
	return (gshort)(16 + 36 * ri + 6 * gi + bi);
}

/*
 * install_rgb:
 *
 * A curses colour number for an RGB colour: installed exactly in @slot
 * when the terminal can redefine colours, else the nearest of 256.
 */
static gshort
install_rgb(
	guint8 r,
	guint8 g,
	guint8 b,
	gshort slot
){
	if (can_change_color() && COLORS >= COLOR_BASE + COLOR_SLOTS)
	{
		init_color(slot, (gshort)(r * 1000 / 255), (gshort)(g * 1000 / 255), (gshort)(b * 1000 / 255));
		return slot;
	}
	if (COLORS >= 256)
		return nearest_256(r, g, b);
	return -1;
}

static gshort
theme_color(
	LatticeTheme *theme,
	const gchar  *name,
	gshort        slot
){
	guint8 r;
	guint8 g;
	guint8 b;

	if (!lattice_theme_get_rgb(theme, name, &r, &g, &b))
		return -1;
	return install_rgb(r, g, b, slot);
}

/* The average of two theme colours, for the extra sender hues. */
static gshort
theme_mix(
	LatticeTheme *theme,
	const gchar  *a,
	const gchar  *b,
	gshort        slot
){
	guint8 r1, g1, b1, r2, g2, b2;

	if (!lattice_theme_get_rgb(theme, a, &r1, &g1, &b1) || !lattice_theme_get_rgb(theme, b, &r2, &g2, &b2))
		return -1;
	return install_rgb((guint8)((r1 + r2) / 2), (guint8)((g1 + g2) / 2), (guint8)((b1 + b2) / 2), slot);
}

static void
apply_theme(
	LatticeTuiBackend *self
){
	LatticeTheme *t;
	gshort view_bg, view_fg, side_bg, head_bg, accent, dim, success, warning, error, card, link,
	       mention_bg, accent_bg, accent_fg, destructive, popover;
	gshort hues[LATTICE_TEXT_SENDER_HUES];
	guint i;

	if (!has_colors())
		return;
	t = lattice_app_get_theme(self->app);
	view_bg = theme_color(t, "view_bg_color", COLOR_BASE + 0);
	view_fg = theme_color(t, "view_fg_color", COLOR_BASE + 1);
	side_bg = theme_color(t, "sidebar_bg_color", COLOR_BASE + 2);
	head_bg = theme_color(t, "headerbar_bg_color", COLOR_BASE + 3);
	accent = theme_color(t, "accent_color", COLOR_BASE + 4);
	dim = theme_color(t, "lattice_dim_fg", COLOR_BASE + 5);
	success = theme_color(t, "success_color", COLOR_BASE + 6);
	warning = theme_color(t, "warning_color", COLOR_BASE + 7);
	card = theme_color(t, "card_bg_color", COLOR_BASE + 8);
	error = theme_color(t, "error_color", COLOR_BASE + 9);
	link = theme_color(t, "lattice_link", COLOR_BASE + 10);
	mention_bg = theme_color(t, "lattice_mention_bg", COLOR_BASE + 11);
	accent_bg = theme_color(t, "accent_bg_color", COLOR_BASE + 12);
	accent_fg = theme_color(t, "accent_fg_color", COLOR_BASE + 13);
	destructive = theme_color(t, "destructive_bg_color", COLOR_BASE + 14);
	popover = theme_color(t, "popover_bg_color", COLOR_BASE + 15);

	/* the same eight sender colours the GTK stylesheet derives */
	hues[0] = accent;
	hues[1] = success;
	hues[2] = warning;
	hues[3] = error;
	hues[4] = link;
	hues[5] = theme_mix(t, "accent_color", "success_color", COLOR_BASE + 16);
	hues[6] = theme_mix(t, "warning_color", "error_color", COLOR_BASE + 17);
	hues[7] = theme_mix(t, "lattice_link", "warning_color", COLOR_BASE + 18);

	init_pair(PAIR_VIEW, view_fg, view_bg);
	init_pair(PAIR_SIDEBAR, view_fg, side_bg);
	init_pair(PAIR_HEADER, view_fg, head_bg);
	init_pair(PAIR_ACCENT, accent, view_bg);
	init_pair(PAIR_DIM, dim, view_bg);
	init_pair(PAIR_STATUS, view_fg, head_bg);
	init_pair(PAIR_SUCCESS, success, head_bg);
	init_pair(PAIR_WARNING, warning, view_bg);
	init_pair(PAIR_COMPOSER, view_fg, card);
	init_pair(PAIR_ERROR, error, view_bg);
	init_pair(PAIR_LINK, link, view_bg);
	init_pair(PAIR_CODE, accent, card);
	init_pair(PAIR_CODE_PILL, error, card);
	init_pair(PAIR_CODE_BOX, view_fg, card);
	init_pair(PAIR_MENTION, view_fg, mention_bg);
	init_pair(PAIR_SIDEBAR_DIM, dim, side_bg);
	init_pair(PAIR_SIDEBAR_SEL, view_fg, card);
	init_pair(PAIR_SIDEBAR_SEL_DIM, dim, card);
	init_pair(PAIR_BADGE, accent_fg, accent_bg);
	init_pair(PAIR_BADGE_HIGHLIGHT, accent_fg, destructive);
	init_pair(PAIR_SIDEBAR_ACCENT, accent, side_bg);
	init_pair(PAIR_SIDEBAR_OK, success, side_bg);
	init_pair(PAIR_SIDEBAR_SEL_OK, success, card);
	init_pair(PAIR_POPUP, view_fg, popover);
	init_pair(PAIR_POPUP_SEL, accent_fg, accent_bg);
	init_pair(PAIR_POPUP_DIM, dim, popover);
	for (i = 0; i < LATTICE_TEXT_SENDER_HUES; i++)
		init_pair((gshort)(PAIR_HUE_0 + (gint)i), hues[i], view_bg);
}

/* ── redraws and status ──────────────────────────────────────────────── */

static void draw(LatticeTuiBackend *self);
static gboolean on_stdin(gint fd, GIOCondition condition, gpointer user_data);
static void apply_start_page(LatticeTuiBackend *self);

static gboolean
redraw_idle(
	gpointer user_data
){
	LatticeTuiBackend *self;

	self = LATTICE_TUI_BACKEND(user_data);
	self->redraw_id = 0;
	/* an external editor has the terminal: draw when it is back */
	if (!self->terminal_lent)
		draw(self);
	return G_SOURCE_REMOVE;
}

static void
on_config_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GError) error = NULL;
	LatticeTuiBackend *self = g_task_get_source_object(task);
	const gchar *text = g_task_get_task_data(task);

	if (!lattice_config_save_finish(LATTICE_CONFIG(source), result, &error))
		text = error->message;
	if (text == NULL)
		return;
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_set_status(self, text);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_save_config:
 *
 * Saves the configuration on lattice's I/O thread (never the UI thread);
 * then shows the failure, or @done (nullable), in the overlay and the
 * status line.
 */
void
lattice_tui_save_config(
	LatticeTuiBackend *self,
	const gchar       *done
){
	GTask *task;

	task = g_task_new(self, NULL, NULL, NULL);
	g_task_set_task_data(task, g_strdup(done), g_free);
	lattice_config_save_async(lattice_app_get_config(self->app), NULL, on_config_saved, task);
}

/*
 * paste_mode:
 *
 * Bracketed paste: the terminal says where a paste begins and ends
 * (paste_key()), so pasted text is never taken for keys.  Only while
 * curses has the terminal.
 */
static void
paste_mode(
	gboolean on
){
	(void)putp(on ? "\033[?2004h" : "\033[?2004l");
	(void)fflush(stdout);
}

/*
 * lattice_tui_lend_terminal:
 *
 * Hands the terminal to a child (the external editor): curses steps
 * aside and the key reader and drawing stop; the main loop (sync,
 * timers) keeps running.  lattice_tui_reclaim_terminal() takes it back.
 */
void
lattice_tui_lend_terminal(
	LatticeTuiBackend *self
){
	if (self->terminal_lent)
		return;
	self->terminal_lent = TRUE;
	g_clear_handle_id(&self->stdin_id, g_source_remove);
	paste_mode(FALSE);
	def_prog_mode();
	endwin();
}

void
lattice_tui_reclaim_terminal(
	LatticeTuiBackend *self
){
	if (!self->terminal_lent)
		return;
	self->terminal_lent = FALSE;
	reset_prog_mode();
	clearok(curscr, TRUE);
	refresh();
	paste_mode(TRUE);
	self->stdin_id = g_unix_fd_add(STDIN_FILENO, G_IO_IN, on_stdin, self);
	lattice_tui_queue_redraw(self);
	lattice_tui_content_shown(self);
}

/*
 * lattice_tui_mark_seen:
 *
 * The read marker follows what is on screen: the open room, or the open
 * thread (a threaded receipt), when the view is at its bottom and
 * nothing hides it (the lock page, the external editor).  A thread was
 * marked read only when it was opened: replies that came while it was
 * on screen marked the room instead, and the thread stayed unread.
 */
void
lattice_tui_mark_seen(
	LatticeTuiBackend *self
){
	if (self->room_id == NULL || self->scroll != 0 || lattice_tui_lock_hides(self))
		return;
	if (self->thread_root != NULL)
		lattice_app_mark_thread_read(self->app, self->room_id, self->thread_root);
	else
		lattice_app_mark_read(self->app, self->room_id);
}

/*
 * lattice_tui_content_shown:
 *
 * The room is on screen again (the app lock opened, or the external
 * editor gave the terminal back): what waited for that happens now.  The
 * open room at its bottom is marked read (new messages that came while
 * nothing was shown were not), and a start page held back by a lock at
 * start-up opens.
 */
void
lattice_tui_content_shown(
	LatticeTuiBackend *self
){
	if (lattice_tui_lock_hides(self))
		return;
	apply_start_page(self);
	lattice_tui_mark_seen(self);
	/* a ring or a request that came meanwhile */
	lattice_tui_poll_waiting(self);
}

void
lattice_tui_queue_redraw(
	LatticeTuiBackend *self
){
	if (self->redraw_id == 0)
		self->redraw_id = g_idle_add(redraw_idle, self);
}

/* A transient status message (an error, a command's output); NULL clears. */
void
lattice_tui_set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->status);
	self->status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

/* ── rooms ───────────────────────────────────────────────────────────── */

static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	guint n;

	self = LATTICE_TUI_BACKEND(user_data);
	n = g_list_model_get_n_items(model);
	/* rows at the live end: following, or counted for "↓ N new" */
	if (added > removed && position + added == n)
	{
		g_autoptr(LatticeTimelineItem) last = g_list_model_get_item(model, n - 1);

		if (lattice_follow_items_added(self->follow, added - removed, lattice_timeline_item_get_is_own(last)))
			self->scroll = 0;
		/* new messages in view: the read marker follows; not behind
		 * the lock page or while the editor has the terminal (nothing
		 * is in view then: lattice_tui_content_shown() catches up) */
		lattice_tui_mark_seen(self);
	}
	lattice_tui_queue_redraw(self);
}

/* Keeps the selection on the open room when the list reorders. */
static void
on_rooms_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeTuiBackend *self;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	self = LATTICE_TUI_BACKEND(user_data);
	for (i = 0; self->room_id != NULL && i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(room), self->room_id) == 0)
			self->room_sel = (gint)i;
	}
	/* a room joined by command opens once sync lists it */
	if (self->pending_room != NULL && lattice_room_list_model_lookup(self->rooms, self->pending_room) != NULL)
	{
		g_autofree gchar *room_id = g_steal_pointer(&self->pending_room);

		lattice_tui_open_room(self, room_id);
	}
	lattice_tui_queue_redraw(self);
}

/*
 * apply_start_page:
 *
 * Once, when the first room list arrives: ui.start_page first-room opens
 * its first room (not an invitation); the default, dashboard, leaves the
 * dashboard up (lattice-tui-dashboard.c).
 */
static void
apply_start_page(
	LatticeTuiBackend *self
){
	g_autofree gchar *start = NULL;

	/* opening a room marks it read: not behind the lock page (unlocking
	 * comes back here through lattice_tui_content_shown()) */
	if (lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)))
		return;
	if (self->started || self->room_id != NULL || self->rooms == NULL ||
	    g_list_model_get_n_items(G_LIST_MODEL(self->rooms)) == 0)
		return;
	self->started = TRUE;
	start = lattice_config_get_string(lattice_app_get_config(self->app), "ui.start_page");
	if (g_strcmp0(start, "first-room") == 0)
	{
		self->room_sel = lattice_tui_rooms_first_openable(self);
		lattice_tui_rooms_open_selected(self);
	}
}

/*
 * lattice_tui_rebind_rooms:
 *
 * LatticeApp::rooms-changed: another account (or none) is active; follow
 * its room list and close a room that is not in it.  A room both accounts
 * are in is closed too: its timeline and its composer are the account's
 * before, and what is written there would go out as that one.
 */
void
lattice_tui_rebind_rooms(
	LatticeTuiBackend *self
){
	LatticeRoomListModel *rooms;

	lattice_tui_security_follow(self);
	lattice_tui_held_follow(self);
	rooms = lattice_app_get_rooms(self->app);
	if (rooms != self->rooms)
	{
		if (self->room_id != NULL && lattice_app_get_timeline(self->app, self->room_id) != self->timeline &&
		    (self->thread_root == NULL ||
		     lattice_app_get_thread_timeline(self->app, self->room_id, self->thread_root) != self->timeline))
			lattice_tui_open_room(self, NULL);
		lattice_tui_images_forget(self);
		if (self->rooms != NULL && self->rooms_changed_id != 0)
			g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
		g_set_object(&self->rooms, rooms);
		self->rooms_changed_id = g_signal_connect_after(self->rooms, "items-changed",
		                                                G_CALLBACK(on_rooms_changed), self);
		lattice_room_list_model_set_filter_text(self->rooms, self->filter->str);
	}
	if (self->room_id != NULL && lattice_room_list_model_lookup(self->rooms, self->room_id) == NULL)
		lattice_tui_open_room(self, NULL);
	apply_start_page(self);
	lattice_tui_queue_redraw(self);
}

/* /directory, /export and /sticker: the frontend runs them; the sync bridge runs the rest. */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	if (lattice_tui_call_command(LATTICE_TUI_BACKEND(user_data), lattice_chat_controller_get_room_id(controller),
	                             command, argument))
		return TRUE;
	if (lattice_tui_thread_command(LATTICE_TUI_BACKEND(user_data), command, argument))
		return TRUE;
	if (lattice_tui_spaces_command(LATTICE_TUI_BACKEND(user_data), command, argument))
		return TRUE;
	if (lattice_tui_lock_command(LATTICE_TUI_BACKEND(user_data), command))
		return TRUE;
	if (lattice_tui_voice_command(LATTICE_TUI_BACKEND(user_data), command))
		return TRUE;
	if (g_strcmp0(command, "read") == 0)
	{
		lattice_tui_reader_read_file(LATTICE_TUI_BACKEND(user_data));
		return TRUE;
	}
	if (g_strcmp0(command, "plugins") == 0)
	{
		lattice_tui_plugins_open(LATTICE_TUI_BACKEND(user_data));
		return TRUE;
	}
	if (g_strcmp0(command, "acl") == 0 || g_strcmp0(command, "restricted") == 0 || g_strcmp0(command, "upgrade") == 0)
	{
		lattice_tui_moderation_open(LATTICE_TUI_BACKEND(user_data));
		return TRUE;
	}
	if (g_strcmp0(command, "pushers") == 0)
	{
		lattice_tui_pushers_open(LATTICE_TUI_BACKEND(user_data));
		return TRUE;
	}
	if (g_strcmp0(command, "export") == 0)
	{
		lattice_tui_export_command(LATTICE_TUI_BACKEND(user_data), argument);
		return TRUE;
	}
	if (g_strcmp0(command, "sticker") == 0)
	{
		lattice_tui_sticker_command(LATTICE_TUI_BACKEND(user_data), argument);
		return TRUE;
	}
	/* /search, /searchall, /find, /query: the search commands */
	if (LATTICE_TUI_BACKEND(user_data)->commands != NULL &&
	    lattice_commands_run_slash(LATTICE_TUI_BACKEND(user_data)->commands, command, argument))
		return TRUE;
	if (g_strcmp0(command, "directory") != 0)
		return FALSE;
	lattice_tui_directory_open(LATTICE_TUI_BACKEND(user_data), argument);
	return TRUE;
}

/*
 * open_view:
 *
 * Shows @room_id (or, with @root_id, one of its threads): its timeline,
 * controller and draft.  The previous room's draft is saved first.
 */
static void
open_view(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeConfig *config;
	g_autofree gchar *format = NULL;

	if (g_strcmp0(room_id, self->room_id) == 0 && g_strcmp0(root_id, self->thread_root) == 0)
		return;
	/* a question about a message is about the room it was written in */
	if (self->overlay == TUI_OVERLAY_SEND_CONFIRM && self->send_controller == self->controller)
	{
		lattice_tui_send_confirm_drop(self);
		lattice_tui_overlay_close(self);
	}
	if (self->room_id != NULL)
		lattice_app_set_typing(self->app, self->room_id, FALSE);
	lattice_tui_composer_save_draft(self);
	if (self->timeline != NULL && self->timeline_changed_id != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_changed_id);
	self->timeline_changed_id = 0;
	g_clear_object(&self->timeline);
	g_clear_object(&self->controller);
	if (self->pinned != NULL)
	{
		g_clear_signal_handler(&self->pinned_changed_id, self->pinned);
		g_clear_object(&self->pinned);
	}
	g_clear_pointer(&self->room_id, g_free);
	/* another room: no search result is marked any more */
	g_clear_pointer(&self->jump_event_id, g_free);
	/* a selection is the transcript's: another one starts with none */
	g_clear_pointer(&self->cursor_id, g_free);
	g_clear_pointer(&self->cursor_start, g_free);
	g_clear_pointer(&self->anchor_id, g_free);
	self->cursor_reveal = FALSE;
	self->jump_scrolled = FALSE;
	g_clear_pointer(&self->thread_root, g_free);
	g_clear_object(&self->completion_items);

	/* a room's timeline, or one thread of it (the thread view) */
	if (root_id != NULL)
	{
		timeline = lattice_app_get_thread_timeline(self->app, room_id, root_id);
		controller = lattice_app_get_thread_controller(self->app, room_id, root_id);
	}
	else
	{
		timeline = lattice_app_get_timeline(self->app, room_id);
		controller = (timeline != NULL) ? lattice_app_get_chat_controller(self->app, room_id) : NULL;
	}
	if (timeline == NULL || controller == NULL)
	{
		lattice_tui_queue_redraw(self);
		return;
	}
	config = lattice_app_get_config(self->app);
	format = lattice_config_get_string(config, "ui.time_format");
	self->time_format = lattice_time_format_from_string(format);
	self->show_receipts = lattice_config_get_boolean(config, "ui.show_read_receipts");
	lattice_tui_set_tab_width((gint)lattice_config_get_int(config, "ui.tab_width"));

	self->room_id = g_strdup(room_id);
	self->thread_root = g_strdup(root_id);
	self->timeline = g_object_ref(timeline);
	self->controller = g_object_ref(controller);
	g_signal_handlers_disconnect_by_func(self->controller, on_room_command, self);
	g_signal_connect(self->controller, "room-command", G_CALLBACK(on_room_command), self);
	self->timeline_changed_id = g_signal_connect_after(timeline, "items-changed",
	                                                   G_CALLBACK(on_timeline_changed), self);
	/* the room's pinned messages: a banner line under the header */
	if (root_id == NULL)
	{
		self->pinned = lattice_pinned_messages_new(self->app, room_id);
		self->pinned_changed_id = g_signal_connect_swapped(self->pinned, "changed",
		                                                   G_CALLBACK(lattice_tui_queue_redraw), self);
	}
	g_clear_object(&self->follow);
	self->follow = lattice_follow_new();
	lattice_follow_set_threshold(self->follow, 0.5);
	self->scroll = 0;

	lattice_chat_controller_update_completion(self->controller, self->completion);
	lattice_composer_completion_set_members(self->completion, lattice_app_get_members(self->app, room_id));
	lattice_composer_completion_set_rooms(self->completion, G_LIST_MODEL(self->rooms));
	lattice_composer_completion_set_emoji_enabled(self->completion,
	                                              lattice_config_get_boolean(config, "composer.emoji_completion"));
	lattice_tui_composer_load_draft(self);
	if (root_id != NULL)
		lattice_app_mark_thread_read(self->app, room_id, root_id);
	else
		/* plugins' room_opened hook and the read marker */
		lattice_app_open_room(self->app, room_id);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_open_room:
 *
 * Shows @room_id: its timeline, controller and draft.  The previous
 * room's draft is saved first.
 */
void
lattice_tui_open_room(
	LatticeTuiBackend *self,
	const gchar       *room_id
){
	open_view(self, room_id, NULL);
}

/*
 * lattice_tui_open_thread:
 *
 * Shows the thread of @root_id in @room_id in the main pane: the thread
 * view, and a composer whose messages are replies in the thread (no
 * draft).  Esc returns to the room.
 */
void
lattice_tui_open_thread(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	if (room_id == NULL || root_id == NULL)
		return;
	if (lattice_app_get_thread_timeline(self->app, room_id, root_id) == NULL)
	{
		lattice_tui_set_status(self, "that message cannot start a thread");
		return;
	}
	open_view(self, room_id, root_id);
}

/* ── help ────────────────────────────────────────────────────────────── */

static const gchar *const help_vi[] = {
	"Normal mode",
	"  j / k               select the next / previous message (5k: five up)",
	"  g g / G             the oldest loaded / the newest",
	"  l / h               into the selected message's thread / back out",
	"  on the selection    r reply  t thread  e edit  + react  p pin  f forward",
	"                      s share  y copy (Markdown)  Y link  v source  d d remove",
	"                      Enter every action;  Esc: nothing selected",
	"  J / K, Down / Up    next / previous room",
	"  i, a                write a message (insert mode; Enter too, nothing selected)",
	"  /                   filter rooms (Enter opens, Esc clears)",
	"  PgUp / PgDn, ^U ^D  scroll the timeline; G or End: newest",
	"  e / r               nothing selected: edit your last / reply to the newest",
	"  R / X               retry / discard the last message that failed",
	"  Esc                 cancel reply or edit",
	"  y / n               accept / decline the open invitation",
	"  I                   room info, members (v verify, i identity)",
	"  A                   accounts (switch, add, sign out)",
	"  S                   settings (every option)",
	"  E                   security & privacy (sessions, recovery, backup)",
	"  V                   open a verification request",
	"  N                   notification rules (switches, keywords, this room)",
	"  T                   threads of this room (Enter opens; Esc in a thread: back)",
	"  P                   spaces: filter the room list, browse a space (b), join",
	"  message badges: \xe2\x9c\x93 verified  \xe2\x9a\xa0 not confirmed  \xe2\x9c\x97 undecryptable",
	"  c                   next theme (saved)",
	"  ?                   this help;  q quit",
	"Commands: /join /leave /invite /kick /ban /unban /topic /nick",
	"  /createroom /createspace [+] name /dm /directory [search] /notify all|mentions|mute /lock /lockpin",
	"  /thread (reply in a thread on the newest message) /threads",
	"  /preview /knock #room [reason] /report [@user|$event] [reason] /ignore /unignore /space name|all",
	"  /poll Q? | A | B  /vote N  /endpoll  /location LAT,LON [text] | live MIN | update LAT,LON | stop",
	"  /call /videocall /hangup /mute [on|off] /camera [on|off] /answer /decline  (calls: audio here)",
	"Insert mode (Esc returns to normal)",
	"  Enter send, Alt+Enter new line, Tab complete; a paste never sends",
	"  Left Right Home End Backspace Del ^W ^U ^K",
	"  Up / Down: history (Up on an empty line edits)",
	NULL
};

static const gchar *const help_emacs[] = {
	"Keys (emacs keymap: always typing)",
	"  Enter send, Alt+Enter new line, Tab complete; a paste never sends",
	"  ^A ^E ^B ^F ^D ^K ^U ^W, Home End Backspace Del",
	"  Up / Down, ^P / ^N   history (Up on an empty line edits)",
	"  Alt+n / Alt+p        next / previous room",
	"  Alt+/                filter rooms (Enter opens, Esc clears)",
	"  PgUp / PgDn          scroll the timeline; Alt+> newest",
	"  Alt+r reply   Alt+R retry failed   Alt+d discard failed",
	"  Alt+y / Alt+k        accept / decline the open invitation",
	"  Alt+i room info, members (v verify, i identity)",
	"  Alt+a accounts   Alt+s settings   Alt+t theme",
	"  Alt+E security & privacy   Alt+V verification request",
	"  Alt+N notification rules (switches, keywords, this room)",
	"  Alt+T threads of this room (Enter opens; Esc in a thread: back)",
	"  Alt+P spaces: filter the room list, browse a space (b), join",
	"  Esc                  cancel reply or edit",
	"  F1 this help;  ^C quit",
	"Commands: /join /leave /invite /kick /ban /unban /topic /nick",
	"  /createroom /createspace [+] name /dm /directory [search] /notify all|mentions|mute /lock /lockpin",
	"  /thread (reply in a thread on the newest message) /threads",
	"  /preview /knock #room [reason] /report [@user|$event] [reason] /ignore /unignore /space name|all",
	"  /poll Q? | A | B  /vote N  /endpoll  /location LAT,LON [text] | live MIN | update LAT,LON | stop",
	"  /call /videocall /hangup /mute [on|off] /camera [on|off] /answer /decline  (calls: audio here)",
	NULL
};

static void
draw_help(
	LatticeTuiBackend *self
){
	const gchar *const *text;
	gint lines;
	gint w;
	gint h;
	gint y;
	gint x;
	gint i;

	text = self->vi ? help_vi : help_emacs;
	for (lines = 0; text[lines] != NULL; lines++)
		;
	w = MIN(self->cols - 4, 68);
	h = lines + 4;
	y = MAX(0, (self->rows - h) / 2);
	x = MAX(0, (self->cols - w) / 2);
	lattice_tui_fill(y, x, h, w, PAIR_POPUP);
	lattice_tui_draw_text(y + 1, x + 2, w - 4, "lattice \xe2\x80\x94 keys", A_BOLD, PAIR_POPUP);
	for (i = 0; i < lines; i++)
		lattice_tui_draw_text(y + 2 + i, x + 2, w - 4, text[i], text[i][0] == ' ' ? A_NORMAL : A_BOLD, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 1, x + 2, w - 4, "any key closes", A_NORMAL, PAIR_POPUP_DIM);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
draw_frame(
	LatticeTuiBackend *self
){
	LatticeConfig *config;
	LatticeTheme *theme;
	gint side_w;
	gint main_x;
	gint main_w;
	gint info_w;
	gint composer_h;
	gint cursor_col;
	gint row;
	gboolean said;
	g_autofree gchar *account = NULL;
	g_autofree gchar *left = NULL;
	g_autofree gchar *right = NULL;
	g_autofree gchar *sync_text = NULL;
	cchar_t bar;
	LatticeRoomListItem *room;

	/* an external editor owns the terminal: nothing is drawn over it */
	if (self->terminal_lent)
		return;

	getmaxyx(stdscr, self->rows, self->cols);
	lattice_tui_images_clear(self);
	config = lattice_app_get_config(self->app);
	theme = lattice_app_get_theme(self->app);
	side_w = (gint)lattice_config_get_int(config, "ui.tui.room_list_width");
	if (side_w > self->cols / 2)
		side_w = self->cols / 2;
	main_x = side_w + 1;
	main_w = self->cols - main_x;
	info_w = lattice_tui_room_info_width(self);
	if (info_w > 0)
		main_w -= info_w + 1;

	/* the app lock hides everything (lattice-tui-lock.c) */
	if (lattice_tui_lock_draw(self))
	{
		refresh();
		lattice_tui_images_flush(self);
		return;
	}
	erase();
	lattice_tui_fill(0, 0, self->rows, self->cols, PAIR_VIEW);

	/* rooms, and a real U+2502 rule (ACS lines print as "x" in some multiplexers) */
	lattice_tui_rooms_draw(self, side_w, self->rows - 1);
	setcchar(&bar, L"\x2502", A_NORMAL, PAIR_DIM, NULL);
	for (row = 0; row < self->rows - 1; row++)
		mvadd_wch(row, side_w, &bar);

	/* the room info column at the right edge (lattice-tui-dashboard.c) */
	if (info_w > 0)
	{
		for (row = 0; row < self->rows - 1; row++)
			mvadd_wch(row, main_x + main_w, &bar);
		lattice_tui_room_info_draw(self, main_x + main_w + 1, info_w, self->rows - 1);
	}

	/* the call line (lattice-tui-call.c), the conversation and the composer */
	composer_h = lattice_tui_composer_height(self);
	{
		gboolean joined = FALSE;
		g_autofree gchar *call = lattice_tui_call_line(self, &joined);
		gint top = 0;

		if (call != NULL)
		{
			g_autoptr(GPtrArray) segs = g_ptr_array_new();
			g_autoptr(GPtrArray) wrapped = g_ptr_array_new_with_free_func(lattice_tui_line_free);
			TuiSeg seg;
			guint i;

			/* at most two rows: the state, then everyone in the call */
			seg.text = call;
			seg.attr = A_BOLD;
			seg.pair = joined ? PAIR_SIDEBAR_SEL : PAIR_SUCCESS;
			g_ptr_array_add(segs, &seg);
			lattice_tui_wrap(wrapped, segs, main_w - 3, 0, 2);
			top = (gint)MIN(wrapped->len, 2u);
			lattice_tui_fill(0, main_x, top, main_w, joined ? PAIR_SIDEBAR_SEL : PAIR_SIDEBAR);
			for (i = 0; i < (guint)top; i++)
				lattice_tui_draw_line(g_ptr_array_index(wrapped, i), (gint)i, main_x + 1, main_w - 2);
		}
		if (lattice_tui_dashboard_shown(self))
			lattice_tui_dashboard_draw(self, top, main_x, main_w, self->rows - 1 - composer_h - 1 - top);
		else
			lattice_tui_timeline_draw(self, top, main_x, main_w, self->rows - 1 - composer_h - 1 - top);
	}
	lattice_tui_fill(self->rows - 1 - composer_h - 1, main_x, 1, main_w, PAIR_VIEW);
	room = (self->room_id != NULL) ? lattice_room_list_model_lookup(self->rooms, self->room_id) : NULL;
	if (room != NULL && (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_INVITE) != 0)
		lattice_tui_draw_text(self->rows - 1 - composer_h - 1, main_x + 2, main_w - 4,
		                      self->vi ? "Invitation — y accept / n decline"
		                               : "Invitation — Alt+y accept / Alt+k decline",
		                      A_BOLD, PAIR_WARNING);
	else if (self->room_id != NULL)
	{
		g_autofree gchar *typing = lattice_app_get_typing_label(self->app, self->room_id);
		g_autofree gchar *live = NULL;

		if (typing != NULL)
			lattice_tui_draw_text(self->rows - 1 - composer_h - 1, main_x + 2, main_w - 4, typing, A_NORMAL,
			                      PAIR_DIM);
		/* nobody typing: the room's live-location shares (lattice-tui-poll.c) */
		else if ((live = lattice_tui_live_line(self)) != NULL)
			lattice_tui_draw_text(self->rows - 1 - composer_h - 1, main_x + 2, main_w - 4, live, A_NORMAL,
			                      PAIR_ACCENT);
	}
	cursor_col = lattice_tui_composer_draw(self, self->rows - 1 - composer_h, main_x + 1, main_w - 2);
	lattice_tui_completion_draw(self, self->rows - 2 - composer_h, main_x + 1, main_w - 2);

	/* the status line */
	account = lattice_app_get_account_label(self->app);
	room = (self->room_id != NULL) ? lattice_room_list_model_lookup(self->rooms, self->room_id) : NULL;
	/* while the first sync loads, the library's line ("Syncing 120 of 400
	 * rooms") stands in for the connection state */
	left = g_strdup_printf(" %s \xe2\x94\x82 %s \xe2\x94\x82 %s%s \xe2\x94\x82 %s",
	                       account != NULL ? account : "not signed in",
	                       lattice_app_get_sync_status(self->app) != NULL
	                       ? lattice_app_get_sync_status(self->app)
	                       : lattice_sync_state_get_label(lattice_app_get_sync_state(self->app)),
	                       room != NULL ? lattice_room_list_item_get_name(room) : "no room",
	                       self->thread_root != NULL ? " \xe2\x96\xb8 thread" : "",
	                       lattice_theme_get_label(theme));
	/* a voice recording's state wins over the transient status, and both
	 * over the account and the room: on a narrow terminal, or a long
	 * message, the left part makes way (an error is never dropped) */
	right = lattice_tui_voice_status(self);
	said = right != NULL || self->status != NULL;
	if (right == NULL && self->status != NULL)
	{
		g_autofree gchar *one_line = g_strdelimit(g_strdup(self->status), "\r\n\t", ' ');
		g_autofree gchar *cut = lattice_tui_ellipsize(one_line, MAX(self->cols - 2, 4));

		right = g_strdup_printf("%s ", cut);
	}
	else if (right == NULL)
		right = g_strdup_printf("%s%s \xc2\xb7 %s ", self->vi ? (self->mode == TUI_MODE_NORMAL ? "NORMAL" :
		                                                         self->mode == TUI_MODE_FILTER ? "FILTER"
		                                                                                       : "INSERT")
		                                                      : "EMACS",
		                        self->gfx != TUI_GFX_NONE ? " \xc2\xb7 images" : "",
		                        self->vi ? "? help" : "F1 help");
	lattice_tui_fill(self->rows - 1, 0, 1, self->cols, PAIR_STATUS);
	{
		gint rw = lattice_tui_text_width(right);
		gint lw = lattice_tui_text_width(left);
		gboolean fits = lw + rw + 1 < self->cols;
		gint room_left = (fits || !said) ? self->cols : MAX(0, self->cols - rw - 2);

		if (room_left >= 8)
		{
			g_autofree gchar *cut = lattice_tui_ellipsize(left, room_left);

			lattice_tui_draw_text(self->rows - 1, 0, room_left, cut, A_NORMAL, PAIR_STATUS);
		}
		if (fits || said)
			lattice_tui_draw_text(self->rows - 1, MAX(0, self->cols - rw), MIN(rw, self->cols), right,
			                      said ? A_BOLD : A_NORMAL, PAIR_STATUS);
	}

	if (self->overlay != TUI_OVERLAY_NONE)
		lattice_tui_overlay_draw(self);
	if (self->help)
		draw_help(self);

	/* the cursor sits in the composer while typing, else hides */
	if (self->mode == TUI_MODE_INSERT && cursor_col >= 0 && !self->help && self->overlay == TUI_OVERLAY_NONE)
	{
		curs_set(1);
		move(self->rows - 1 - 1, cursor_col);
	}
	else
		curs_set(0);
	/* the minibuffer over the bottom rows (it places the cursor in a prompt) */
	if (self->overlay == TUI_OVERLAY_NONE && !self->help)
		lattice_tui_minibuffer_draw(self);
	refresh();
	lattice_tui_images_flush(self);
}

/*
 * next_theme:
 *
 * Cycles to the next theme through liblattice, which validates it, stores
 * `ui.theme` and saves the config preserving its comments.
 */
static void
next_theme(
	LatticeTuiBackend *self
){
	g_autoptr(GListModel) themes = NULL;
	g_autoptr(LatticeTheme) chosen = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *message = NULL;
	const gchar *current;
	guint n;
	guint i;
	guint next;

	themes = lattice_app_list_themes(self->app);
	n = g_list_model_get_n_items(themes);
	current = lattice_theme_get_nick(lattice_app_get_theme(self->app));
	next = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), current) == 0)
			next = (i + 1) % n;
	}
	chosen = g_list_model_get_item(themes, next);
	if (lattice_app_set_theme(self->app, lattice_theme_get_nick(chosen), &error))
		message = g_strdup_printf("theme: %s (saved)", lattice_theme_get_label(chosen));
	else
		message = g_strdup(error->message);
	lattice_tui_set_status(self, message);
	apply_theme(self);
}

/* ── actions shared by both keymaps ──────────────────────────────────── */

/* "Send anyway" (TuiSendAgain): the failed message that was asked about. */
static void
retry_again(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	g_autoptr(GError) error = NULL;

	lattice_tui_set_status(self, lattice_chat_controller_retry(controller, data, &error) ? "sending again"
	                                                                                     : error->message);
}

static void
retry_failed(
	LatticeTuiBackend *self
){
	LatticeTimelineItem *failed;
	g_autoptr(GError) error = NULL;

	if (self->controller == NULL)
		return;
	failed = lattice_chat_controller_get_last_failed(self->controller);
	if (failed == NULL)
	{
		lattice_tui_set_status(self, "nothing to retry");
		return;
	}
	if (!lattice_chat_controller_retry(self->controller, lattice_timeline_item_get_txn_id(failed), &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_tui_send_confirm_ask(self, self->controller, error->message, FALSE, retry_again,
			                             g_strdup(lattice_timeline_item_get_txn_id(failed)), g_free);
		else
			lattice_tui_set_status(self, error->message);
	}
	else
		lattice_tui_set_status(self, "sending again");
}

static void
discard_failed(
	LatticeTuiBackend *self
){
	LatticeTimelineItem *failed;
	g_autoptr(GError) error = NULL;

	if (self->controller == NULL)
		return;
	failed = lattice_chat_controller_get_last_failed(self->controller);
	if (failed == NULL)
	{
		lattice_tui_set_status(self, "nothing to discard");
		return;
	}
	if (!lattice_chat_controller_discard(self->controller, lattice_timeline_item_get_txn_id(failed), &error))
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_set_status(self, "discarded");
}

static void
on_invite_answered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_tui_set_status(self, error->message);
	g_object_unref(self);
}

/*
 * answer_invite:
 *
 * y / n on an open invitation.  Returns FALSE when the open room is not
 * an invitation (the key means something else then).
 */
gboolean
lattice_tui_answer_invite(
	LatticeTuiBackend *self,
	gboolean           accept
){
	LatticeRoomListItem *item;
	LatticeRoom *room;

	item = (self->room_id != NULL) ? lattice_room_list_model_lookup(self->rooms, self->room_id) : NULL;
	if (item == NULL || (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) == 0)
		return FALSE;
	room = lattice_app_get_room(self->app, self->room_id);
	if (room == NULL)
		return FALSE;
	if (accept)
		lattice_room_accept_invite_async(room, NULL, on_invite_answered, g_object_ref(self));
	else
		lattice_room_decline_invite_async(room, NULL, on_invite_answered, g_object_ref(self));
	lattice_tui_set_status(self, accept ? "joining…" : "declining…");
	return TRUE;
}

/*
 * composer_key:
 *
 * A key for the composer, plus typing notifications: an edit that
 * leaves text says "typing" (liblattice debounces), an empty line or a
 * sent message says "stopped".
 */
static void
composer_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	g_autofree gchar *before = g_strdup(self->line->str);

	lattice_tui_composer_key(self, ch, function_key, alt);
	if (self->room_id != NULL && g_strcmp0(before, self->line->str) != 0)
		lattice_app_set_typing(self->app, self->room_id, self->line->len > 0);
}

/* Reply to the newest message from someone else. */
void
lattice_tui_reply_newest(
	LatticeTuiBackend *self
){
	GListModel *list;
	guint n;

	if (self->controller == NULL)
		return;
	list = G_LIST_MODEL(self->timeline);
	for (n = g_list_model_get_n_items(list); n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, n - 1);

		if (!lattice_timeline_item_get_is_own(item) &&
		    lattice_chat_controller_can_reply(self->controller, item))
		{
			lattice_chat_controller_set_reply_to(self->controller, lattice_timeline_item_get_event_id(item));
			self->mode = TUI_MODE_INSERT;
			return;
		}
	}
}

void
lattice_tui_edit_last(
	LatticeTuiBackend *self
){
	g_autofree gchar *text = NULL;

	if (self->controller != NULL && lattice_chat_controller_start_edit_last(self->controller, &text))
	{
		lattice_tui_composer_begin_edit(self, text);
		self->mode = TUI_MODE_INSERT;
	}
	else
		lattice_tui_set_status(self, "nothing of yours to edit");
}

/* Escape: close completion, leave reply or edit (an edit's text goes). */
gboolean
lattice_tui_cancel_mode(
	LatticeTuiBackend *self
){
	gboolean editing;

	if (self->controller == NULL)
		return FALSE;
	editing = lattice_chat_controller_get_editing(self->controller) != NULL;
	if (!editing && lattice_chat_controller_get_reply_to(self->controller) == NULL)
	{
		/* nothing to cancel in a thread: back to its room */
		if (self->thread_root != NULL)
		{
			g_autofree gchar *room_id = g_strdup(self->room_id);

			lattice_tui_open_room(self, room_id);
			return TRUE;
		}
		return FALSE;
	}
	lattice_chat_controller_cancel(self->controller);
	if (editing)
		lattice_tui_composer_end_edit(self);
	return TRUE;
}

/* The room filter: typing edits it live through the model. */
static void
filter_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (!function_key && ch == 27)
	{
		g_string_truncate(self->filter, 0);
		self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	}
	else if (!function_key && (ch == '\r' || ch == '\n'))
	{
		self->room_sel = 0;
		lattice_tui_rooms_open_selected(self);
		self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	}
	else if ((function_key && ch == KEY_BACKSPACE) || (!function_key && (ch == 127 || ch == 8)))
	{
		const gchar *prev = g_utf8_find_prev_char(self->filter->str, self->filter->str + self->filter->len);

		g_string_truncate(self->filter, prev != NULL ? (gsize)(prev - self->filter->str) : 0);
	}
	else if (!function_key && ch >= 32 && g_unichar_validate((gunichar)ch) && self->filter->len < 128)
		g_string_append_unichar(self->filter, (gunichar)ch);
	lattice_room_list_model_set_filter_text(self->rooms, self->filter->str);
	self->room_sel = 0;
}

/*
 * draw:
 *
 * One frame; the widgets it drew refresh, the others rest
 * (lattice_tui_widgets_frame_end()).
 */
static void
draw(
	LatticeTuiBackend *self
){
	lattice_tui_widgets_frame_begin(self);
	draw_frame(self);
	lattice_tui_widgets_frame_end(self);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/*
 * handle_key:
 *
 * One key, routed by mode and keymap.  Returns FALSE to quit.
 */
static gboolean
handle_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	gint page;

	page = MAX(1, self->rows - 6);
	if (self->help)
	{
		self->help = FALSE;
		return TRUE;
	}
	if (function_key && ch == KEY_RESIZE)
		return TRUE;
	/* the app lock: every key restarts its clock; locked, it takes them
	 * all, and the mouse does nothing (no click reaches the room list) */
	if (function_key && ch == KEY_MOUSE && lattice_tui_lock_mouse(self))
		return TRUE;
	/* Ctrl+C quits a locked lattice, whatever the keymap makes of it: the
	 * lock page says so, and it needs no secret */
	if (!function_key && ch == 3 && lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)))
		return FALSE;
	if (!(function_key && ch == KEY_MOUSE) && lattice_tui_lock_key(self, ch, function_key))
		return TRUE;
	/* a voice message being recorded or previewed has the keys, but for a
	 * question about sending it */
	if (!(function_key && ch == KEY_MOUSE) && self->overlay != TUI_OVERLAY_SEND_CONFIRM &&
	    self->overlay != TUI_OVERLAY_PASSPHRASE && lattice_tui_voice_key(self, ch, function_key))
		return TRUE;
	/* the room info column while it has the keys, then the dashboard's
	 * own keys (lattice-tui-dashboard.c) */
	if (!(function_key && ch == KEY_MOUSE) && self->overlay == TUI_OVERLAY_NONE && self->info_focus &&
	    lattice_tui_room_info_width(self) > 0 && lattice_tui_room_info_key(self, ch, function_key))
		return TRUE;
	if (!(function_key && ch == KEY_MOUSE) && lattice_tui_dashboard_key(self, ch, function_key))
		return TRUE;
	/* key sequences and the minibuffer (lattice-tui-keys.c): C-x C-f,
	 * M-x, C-c C-c, the SPC leader; an open prompt takes every key */
	if (!(function_key && ch == KEY_MOUSE) && self->overlay == TUI_OVERLAY_NONE &&
	    self->mode != TUI_MODE_FILTER && lattice_tui_keys_handle(self, ch, function_key, alt))
		return !self->quit_requested;
	/* Ctrl+C quits where it is not a prefix (the vim profile); in the
	 * query pane it starts C-c C-f (save as a smart folder) */
	if (!function_key && ch == 3 && self->overlay != TUI_OVERLAY_QUERY)
		return FALSE;
	if (self->overlay != TUI_OVERLAY_NONE)
	{
		if (!(function_key && ch == KEY_MOUSE))
			lattice_tui_overlay_key(self, ch, function_key, alt);
		else
		{
			MEVENT ignored;

			(void)getmouse(&ignored);
		}
		return TRUE;
	}

	/* everywhere: scrolling and the mouse */
	if (function_key && ch == KEY_PPAGE)
	{
		lattice_tui_timeline_scroll(self, page);
		return TRUE;
	}
	if (function_key && ch == KEY_NPAGE)
	{
		lattice_tui_timeline_scroll(self, -page);
		return TRUE;
	}
	if (function_key && ch == KEY_MOUSE)
	{
		MEVENT ev;

		if (getmouse(&ev) == OK)
		{
			/* the wheel: ui.scroll_speed's lines a notch */
			guint lines = lattice_follow_wheel_lines((gint)lattice_config_get_int(lattice_app_get_config(self->app),
			                                                                       "ui.scroll_speed"));

			if ((ev.bstate & BUTTON4_PRESSED) != 0)
				lattice_tui_timeline_scroll(self, (gint)lines);
			else if ((ev.bstate & BUTTON5_PRESSED) != 0)
				lattice_tui_timeline_scroll(self, -(gint)lines);
			else if ((ev.bstate & (BUTTON1_CLICKED | BUTTON1_PRESSED)) != 0)
			{
				gint side_w = (gint)lattice_config_get_int(lattice_app_get_config(self->app),
				                                          "ui.tui.room_list_width");

				/* the minibuffer lies over whatever is under it */
				if (lattice_tui_minibuffer_click(self, ev.y))
					return TRUE;
				if (ev.x < MIN(side_w, self->cols / 2))
					lattice_tui_rooms_click(self, ev.y);
				else if (self->vi)
					self->mode = TUI_MODE_INSERT;
			}
		}
		return TRUE;
	}

	if (self->mode == TUI_MODE_FILTER)
	{
		filter_key(self, ch, function_key);
		return TRUE;
	}

	/* emacs: Alt chords are the commands, everything else is typing */
	if (!self->vi)
	{
		if (function_key && ch == KEY_F(1))
		{
			self->help = TRUE;
			return TRUE;
		}
		if (alt)
		{
			switch (ch)
			{
			case 'n': lattice_tui_rooms_move(self, 1); return TRUE;
			case 'p': lattice_tui_rooms_move(self, -1); return TRUE;
			case '/': self->mode = TUI_MODE_FILTER; return TRUE;
			case '>': lattice_tui_timeline_bottom(self); return TRUE;
			case 'r': lattice_tui_reply_newest(self); return TRUE;
			case 'R': retry_failed(self); return TRUE;
			case 't': next_theme(self); return TRUE;
			case 'e': lattice_tui_edit_last(self); return TRUE;
			case 'd': discard_failed(self); return TRUE;
			case 'y': lattice_tui_answer_invite(self, TRUE); return TRUE;
			case 'k': lattice_tui_answer_invite(self, FALSE); return TRUE;
			case 'i': lattice_tui_room_info_toggle(self); return TRUE;
			case 'a': lattice_tui_overlay_open(self, TUI_OVERLAY_ACCOUNTS); return TRUE;
			case 's': lattice_tui_overlay_open(self, TUI_OVERLAY_SETTINGS); return TRUE;
			case 'E': lattice_tui_security_open(self); return TRUE;
			case 'V': lattice_tui_verify_open(self); return TRUE;
			case 'N': lattice_tui_notifications_open(self); return TRUE;
			case 'T': lattice_tui_threads_open(self); return TRUE;
			case 'P': lattice_tui_spaces_open(self); return TRUE;
			default: break;
			}
		}
		if (!function_key && !alt && ch == 27)
		{
			if (!lattice_tui_cancel_mode(self))
				composer_key(self, ch, FALSE, FALSE);
			return TRUE;
		}
		self->mode = TUI_MODE_INSERT;
		composer_key(self, ch, function_key, alt);
		return TRUE;
	}

	/* vi insert mode */
	if (self->mode == TUI_MODE_INSERT)
	{
		if (!function_key && !alt && ch == 27)
		{
			/* Esc closes completion first, then leaves insert mode */
			if (self->completion_items != NULL)
				composer_key(self, ch, FALSE, FALSE);
			else
				self->mode = TUI_MODE_NORMAL;
			return TRUE;
		}
		composer_key(self, ch, function_key, alt);
		return TRUE;
	}

	/* vi normal mode */
	if (function_key)
	{
		switch (ch)
		{
		case KEY_DOWN: lattice_tui_rooms_move(self, 1); break;
		case KEY_UP: lattice_tui_rooms_move(self, -1); break;
		case KEY_END: lattice_tui_timeline_bottom(self); break;
		case KEY_HOME: lattice_tui_timeline_scroll(self, 1 << 20); break;
		case KEY_ENTER: self->mode = TUI_MODE_INSERT; break;
		default: break;
		}
		return TRUE;
	}
	switch (ch)
	{
	case 'q':
		return FALSE;
	case 'j': lattice_tui_rooms_move(self, 1); break;
	case 'k': lattice_tui_rooms_move(self, -1); break;
	case 'i':
	case 'a':
	case '\r':
	case '\n':
		/* with no room open, signed in: type /join, /dm or /createroom */
		if (self->controller != NULL || (ch == 'i' && lattice_app_get_active_account(self->app) != NULL))
			self->mode = TUI_MODE_INSERT;
		break;
	case '/': self->mode = TUI_MODE_FILTER; break;
	case '?': self->help = TRUE; break;
	case 'c': next_theme(self); break;            /* t: reply in a thread now */
	case 'G': lattice_tui_timeline_bottom(self); break;
	case 4: lattice_tui_timeline_scroll(self, -page / 2); break;  /* Ctrl+D */
	case 21: lattice_tui_timeline_scroll(self, page / 2); break;  /* Ctrl+U */
	case 5: lattice_tui_timeline_scroll(self, -1); break;         /* Ctrl+E: a line toward the newest */
	case 25: lattice_tui_timeline_scroll(self, 1); break;         /* Ctrl+Y: a line toward the oldest */
	case 'e': lattice_tui_edit_last(self); break;
	case 'r': lattice_tui_reply_newest(self); break;
	case 'R': retry_failed(self); break;
	case 'X': discard_failed(self); break;
	case 'y': lattice_tui_answer_invite(self, TRUE); break;
	case 'n': lattice_tui_answer_invite(self, FALSE); break;
	case 'I': lattice_tui_room_info_toggle(self); break;
	case 'A': lattice_tui_overlay_open(self, TUI_OVERLAY_ACCOUNTS); break;
	case 'S': lattice_tui_overlay_open(self, TUI_OVERLAY_SETTINGS); break;
	case 'E': lattice_tui_security_open(self); break;
	case 'V': lattice_tui_verify_open(self); break;
	case 'N': lattice_tui_notifications_open(self); break;
	case 'T': lattice_tui_threads_open(self); break;
	case 'P': lattice_tui_spaces_open(self); break;
	case 27: lattice_tui_cancel_mode(self); break;
	default: break;
	}
	return TRUE;
}

/* ── pasting ─────────────────────────────────────────────────────────── */

/* The remains of a paste: keys this soon after its end were not typed. */
#define PASTE_TAIL_USEC (50 * G_TIME_SPAN_MILLISECOND)

/* Whether the keys go into a line of text: pasted text may only go there,
 * never where a letter is a command. */
static gboolean
field_has_keys(
	LatticeTuiBackend *self
){
	if (lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)))
		return !self->lock_busy;
	if (self->lock_setting)
		return TRUE;
	switch (self->overlay)
	{
	case TUI_OVERLAY_PASSPHRASE:
		return TRUE;
	case TUI_OVERLAY_LOGIN:
		return self->login_step == TUI_LOGIN_SERVER || self->login_step == TUI_LOGIN_PASSWORD;
	case TUI_OVERLAY_QR_LOGIN:
	case TUI_OVERLAY_ACCOUNT_ADMIN:
		return lattice_tui_qr_login_editing(self);
	case TUI_OVERLAY_MODERATION:
		return self->mod_edit != 0;
	case TUI_OVERLAY_STICKERS:
		return self->ov_finding;
	case TUI_OVERLAY_QUERY:
		return !self->query_prefix;
	case TUI_OVERLAY_NONE:
		return self->mode == TUI_MODE_FILTER;
	default:
		return self->ov_editing || self->ov_finding;
	}
}

/*
 * paste_done:
 *
 * The pasted text, whole: into the minibuffer's prompt, into the field
 * that has the keys (one line of it), or into the composer, line breaks
 * and all.  Anywhere else it is dropped, for there it would be commands.
 */
static void
paste_done(
	LatticeTuiBackend *self
){
	g_autofree gchar *text = g_string_free(g_steal_pointer(&self->paste), FALSE);
	g_autofree gchar *line = lattice_tui_paste_line(text);
	gboolean locked = lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)) || self->lock_setting;
	const gchar *p;

	if (*text == '\0' || (self->help && !locked))
		goto out;
	if (!locked && self->overlay == TUI_OVERLAY_NONE && self->voice_recorder == NULL && self->minibuffer != NULL &&
	    lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		lattice_minibuffer_insert(self->minibuffer, line);
	else if (field_has_keys(self))
	{
		/* one line has no key in it but its characters */
		for (p = line; *p != '\0' && field_has_keys(self); p = g_utf8_next_char(p))
			(void)handle_key(self, (wint_t)g_utf8_get_char(p), FALSE, FALSE);
	}
	else if (self->overlay == TUI_OVERLAY_NONE && self->voice_recorder == NULL &&
	         (self->controller != NULL || self->mode == TUI_MODE_INSERT))
	{
		if (self->keymap != NULL)
			lattice_keymap_reset(self->keymap);
		self->info_focus = FALSE;
		self->mode = TUI_MODE_INSERT;
		lattice_tui_composer_paste(self, text);
		if (self->room_id != NULL)
			lattice_app_set_typing(self->app, self->room_id, self->line->len > 0);
		if (self->paste_cut)
			lattice_tui_set_status(self, "The paste was too long: its end is missing");
	}
	else
		lattice_tui_set_status(self, "There is nothing to paste into here");
out:
	/* it may have been a passphrase */
	lattice_secret_free(g_steal_pointer(&text));
	lattice_secret_free(g_steal_pointer(&line));
}

/*
 * paste_key:
 *
 * Takes what belongs to a paste: everything between the terminal's two
 * marks (paste_mode()), however many reads it takes, and what follows the
 * end mark at once, which a text with an end mark of its own would
 * otherwise have typed.  Returns FALSE for a key.
 */
static gboolean
paste_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	gint64 now = g_get_monotonic_time();

	if (function_key && (ch == TUI_KEY_PASTE_BEGIN || ch == TUI_KEY_PASTE_END))
	{
		if (ch == TUI_KEY_PASTE_BEGIN && !self->paste_open)
		{
			self->paste_open = TRUE;
			self->paste_cr = FALSE;
			self->paste_cut = FALSE;
			if (self->paste == NULL)
				self->paste = g_string_new(NULL);
		}
		else if (ch == TUI_KEY_PASTE_END && self->paste_open)
		{
			self->paste_open = FALSE;
			self->paste_ended_at = now;
		}
		return TRUE;
	}
	if (!self->paste_open)
	{
		if (self->paste_ended_at == 0 || now - self->paste_ended_at > PASTE_TAIL_USEC)
			return FALSE;
		self->paste_ended_at = now;
		if (self->paste == NULL)
			self->paste = g_string_new(NULL);
	}
	/* an escape sequence in the text came as a key: no text */
	if (!function_key && !self->paste_cut)
		self->paste_cut = !lattice_tui_paste_add(self->paste, &self->paste_cr, (gunichar)ch);
	return TRUE;
}

/*
 * on_stdin:
 *
 * Reads every key waiting.  An Escape followed at once by another key is
 * Alt+that key (terminals send Alt as an ESC prefix).
 */
static gboolean
on_stdin(
	gint         fd,
	GIOCondition condition,
	gpointer     user_data
){
	LatticeTuiBackend *self;
	wint_t ch;
	gint kind;

	(void)fd;
	(void)condition;
	self = LATTICE_TUI_BACKEND(user_data);
	while ((kind = get_wch(&ch)) != ERR)
	{
		gboolean alt = FALSE;

		if (paste_key(self, ch, kind == KEY_CODE_YES))
		{
			g_clear_pointer(&self->status, g_free);
			continue;
		}
		if (kind == OK && ch == 27)
		{
			wint_t next;
			gint next_kind = get_wch(&next);

			if (next_kind != ERR)
			{
				alt = TRUE;
				ch = next;
				kind = next_kind;
			}
		}
		if (self->status != NULL && !(kind == KEY_CODE_YES && ch == KEY_MOUSE))
			g_clear_pointer(&self->status, g_free);
		if (!handle_key(self, ch, kind == KEY_CODE_YES, alt))
		{
			g_main_loop_quit(self->loop);
			return G_SOURCE_REMOVE;
		}
	}
	/* everything there is of a paste has come */
	if (self->paste != NULL && !self->paste_open)
		paste_done(self);
	/* a verification request, a ring that waited for the user to finish */
	lattice_tui_verify_demo_hook(self);
	lattice_tui_poll_waiting(self);
	draw(self);
	return G_SOURCE_CONTINUE;
}

/* SIGWINCH: the new size from the terminal, then a full redraw. */
static gboolean
on_resize(
	gpointer user_data
){
	LatticeTuiBackend *self;
	struct winsize ws;

	self = LATTICE_TUI_BACKEND(user_data);
	if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0 && ws.ws_col > 0)
		resizeterm(ws.ws_row, ws.ws_col);
	clearok(curscr, TRUE);
	draw(self);
	return G_SOURCE_CONTINUE;
}

static gboolean
on_quit_signal(
	gpointer user_data
){
	g_main_loop_quit(LATTICE_TUI_BACKEND(user_data)->loop);
	return G_SOURCE_CONTINUE;
}

/* a plugin's answer of more than a line (lattice.show()): the reader */
static void
on_plugin_show(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *text,
	gpointer     user_data
){
	(void)app;
	(void)plugin_id;
	lattice_tui_reader_open(user_data, title, text);
}

/* a plugin's media picker (/gif-search): the picker overlay */
static void
on_plugin_media_picker(
	LatticeApp         *app,
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	(void)app;
	lattice_tui_media_picker_open(user_data, picker);
}

static void
on_theme_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	apply_theme(LATTICE_TUI_BACKEND(user_data));
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* An option changed, here or in another lattice: drawing reads them. */
static void
on_option_changed(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	(void)config;
	(void)key;
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* A save nobody waited for: the change is in force, but not on disk. */
static void
on_save_failed(
	LatticeConfig *config,
	const gchar   *message,
	gpointer       user_data
){
	(void)config;
	lattice_tui_set_status(LATTICE_TUI_BACKEND(user_data), message);
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/*
 * on_log:
 *
 * While curses owns the terminal a log line on stderr would scribble
 * over the screen: messages and warnings go to the status line instead
 * (liblattice logs no secrets and no message content).  Errors keep the
 * default handler, which aborts.
 */
static void
on_log(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	LatticeTuiBackend *self;

	self = LATTICE_TUI_BACKEND(user_data);
	if ((level & (G_LOG_LEVEL_ERROR | G_LOG_FLAG_FATAL)) != 0)
	{
		g_log_default_handler(domain, level, message, NULL);
		return;
	}
	/* logging.level decides; logging.file still gets every line */
	lattice_log_write(domain, level, message);
	if ((level & G_LOG_LEVEL_DEBUG) != 0 || !lattice_log_level_enabled(level))
		return;
	lattice_tui_set_status(self, message);
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
tui_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "tui";
}

static const gchar *
tui_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "terminal frontend (ncursesw)";
}

static gboolean
tui_is_available(
	LatticeBackend  *backend,
	GError         **error
){
	const gchar *term;

	(void)backend;
	term = g_getenv("TERM");
	if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "stdin/stdout is not a terminal");
		return FALSE;
	}
	if (term == NULL || *term == '\0' || strcmp(term, "dumb") == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND, "TERM is unset or dumb");
		return FALSE;
	}
	return TRUE;
}

static void
tui_image_free(
	gpointer data
){
	TuiImage *image;

	image = data;
	g_free(image->hash);
	g_free(image->mxc);
	g_free(image);
}

static gint
tui_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeTuiBackend *self;
	LatticeConfig *config;
	g_autofree gchar *keymap = NULL;
	g_autofree gchar *images = NULL;
	guint winch_id;
	guint term_id;
	gulong theme_id;
	gulong option_id;
	gulong failed_id;
	gulong show_id;
	gulong picker_id;
	GLogFunc log_handler;
	gint saved_stderr;

	(void)argc;
	(void)argv;
	saved_stderr = -1;
	self = LATTICE_TUI_BACKEND(backend);
	self->app = app;
	config = lattice_app_get_config(app);
	/* keys: ui.keymap (lattice-tui-keys.c) sets self->vi: modal for doom
	 * and vim */
	(void)keymap;
	lattice_tui_dashboard_init(self);
	lattice_tui_keys_init(self);
	self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	self->mouse = lattice_config_get_boolean(config, "ui.tui.mouse");
	/* make tui-smoke (LATTICE_TUI_SMOKE_MEMORY_SECRETS=1, --demo): an
	 * app-lock PIN in memory, as no keyring is reachable from the test's
	 * private terminal */
	if (g_strcmp0(g_getenv("LATTICE_TUI_SMOKE_MEMORY_SECRETS"), "1") == 0 && lattice_app_get_demo(app))
		lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(app));
	images = lattice_config_get_string(config, "ui.tui.images");

	/* ask the terminal about graphics before curses owns it (bounded wait) */
	self->gfx = lattice_tui_gfx_detect(images);

	/* read and compiled on a worker; they register once the loop runs */
	g_signal_connect_swapped(lattice_app_get_plugins(app), "loaded", G_CALLBACK(lattice_tui_queue_redraw), self);
	lattice_plugin_manager_load_all_async(lattice_app_get_plugins(app), NULL, NULL, NULL);
	lattice_app_preload(app);
	g_signal_connect_swapped(lattice_app_get_stickers(app), "loaded", G_CALLBACK(lattice_tui_queue_redraw), self);
	self->rooms = g_object_ref(lattice_app_get_rooms(app));
	self->rooms_changed_id = g_signal_connect_after(self->rooms, "items-changed", G_CALLBACK(on_rooms_changed), self);
	lattice_tui_held_follow(self);

	setlocale(LC_ALL, "");
	set_escdelay(25);
	/*
	 * While curses owns the terminal, a library writing to stderr on its
	 * own (libva and GStreamer's plugin scanner print as the media stack
	 * starts for a call) would scribble over the screen.  GLib logs go to
	 * the status line (on_log); a stderr that IS the terminal goes to
	 * /dev/null until endwin(), a redirected one is left alone.
	 */
	if (isatty(STDERR_FILENO) && isatty(STDOUT_FILENO))
	{
		gint null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);

		saved_stderr = (null_fd >= 0) ? fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3) : -1;
		if (saved_stderr >= 0)
			(void)dup2(null_fd, STDERR_FILENO);
		if (null_fd >= 0)
			close(null_fd);
	}
	initscr();
	log_handler = g_log_set_default_handler(on_log, self);
	lattice_log_set_stderr(FALSE);
	raw();
	noecho();
	nonl();
	keypad(stdscr, TRUE);
	/* the marks around a paste, as keys of their own */
	(void)define_key("\033[200~", TUI_KEY_PASTE_BEGIN);
	(void)define_key("\033[201~", TUI_KEY_PASTE_END);
	paste_mode(TRUE);
	nodelay(stdscr, TRUE);
	curs_set(0);
	if (has_colors())
	{
		start_color();
		use_default_colors();
	}
	if (self->mouse)
		mousemask(BUTTON1_CLICKED | BUTTON1_PRESSED | BUTTON4_PRESSED | BUTTON5_PRESSED, NULL);
	apply_theme(self);
	theme_id = g_signal_connect(app, "notify::theme", G_CALLBACK(on_theme_notify), self);
	option_id = g_signal_connect(lattice_app_get_config(app), "changed", G_CALLBACK(on_option_changed), self);
	failed_id = g_signal_connect(lattice_app_get_config(app), "save-failed", G_CALLBACK(on_save_failed), self);
	show_id = g_signal_connect(app, "plugin-show", G_CALLBACK(on_plugin_show), self);
	picker_id = g_signal_connect(app, "plugin-media-picker", G_CALLBACK(on_plugin_media_picker), self);

	/* the start page: the dashboard, or the first room (not an invitation) */
	apply_start_page(self);
	if (!self->vi)
		self->mode = TUI_MODE_INSERT;

	/* outside the demo: prompt, notifier, stored accounts, the login screen */
	lattice_tui_accounts_start(self);
	lattice_tui_lock_attach(self);
	lattice_tui_call_start(self);
	lattice_tui_call_screenshot(self);
	lattice_tui_verify_demo_hook(self);
	/* the demo's media picker, for make tui-smoke and the screenshots */
	if (g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "1") == 0)
		lattice_app_open_demo_media_picker(app, self->room_id != NULL ? self->room_id : LATTICE_DEMO_ROOM_ID);
	else if (lattice_app_get_demo(app) && g_strcmp0(g_getenv("LATTICE_SCREENSHOT_GIF_PICKER"), "cards") == 0)
		lattice_app_open_demo_choices(app, LATTICE_DEMO_ROOM_ID);

	self->loop = g_main_loop_new(NULL, FALSE);
	self->stdin_id = g_unix_fd_add(STDIN_FILENO, G_IO_IN, on_stdin, self);
	winch_id = g_unix_signal_add(SIGWINCH, on_resize, self);
	term_id = g_unix_signal_add(SIGTERM, on_quit_signal, self);
	draw(self);
	g_main_loop_run(self->loop);

	g_clear_handle_id(&self->stdin_id, g_source_remove);
	g_source_remove(winch_id);
	g_source_remove(term_id);
	if (self->redraw_id != 0)
		g_source_remove(self->redraw_id);
	self->redraw_id = 0;
	if (self->room_id != NULL)
		lattice_app_set_typing(app, self->room_id, FALSE);
	lattice_tui_accounts_stop(self);
	lattice_tui_security_stop(self);
	lattice_tui_export_stop(self);
	lattice_tui_call_stop(self);
	lattice_tui_images_forget(self);
	lattice_tui_composer_save_draft(self);
	lattice_tui_images_clear(self);
	lattice_tui_voice_shutdown(self);
	lattice_tui_dashboard_free(self);
	lattice_tui_keys_free(self);
	paste_mode(FALSE);
	endwin();
	if (saved_stderr >= 0)
	{
		(void)dup2(saved_stderr, STDERR_FILENO);
		close(saved_stderr);
	}
	g_log_set_default_handler(log_handler, NULL);
	lattice_log_set_stderr(TRUE);

	g_signal_handler_disconnect(app, theme_id);
	g_signal_handler_disconnect(lattice_app_get_config(app), option_id);
	g_signal_handler_disconnect(lattice_app_get_config(app), failed_id);
	g_signal_handler_disconnect(app, show_id);
	g_signal_handler_disconnect(app, picker_id);
	if (self->media_picker != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->media_picker, self);
		lattice_media_picker_close(self->media_picker);
		g_clear_object(&self->picker_card);
		g_clear_object(&self->media_picker);
	}
	g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	g_signal_handlers_disconnect_by_func(lattice_app_get_plugins(app), lattice_tui_queue_redraw, self);
	g_signal_handlers_disconnect_by_func(lattice_app_get_stickers(app), lattice_tui_queue_redraw, self);
	if (self->drafts_loaded_id != 0)
		g_signal_handler_disconnect(lattice_app_get_drafts(app), self->drafts_loaded_id);
	self->drafts_loaded_id = 0;
	if (self->timeline != NULL && self->timeline_changed_id != 0)
		g_signal_handler_disconnect(self->timeline, self->timeline_changed_id);
	self->timeline_changed_id = 0;
	if (self->controller != NULL)
		g_signal_handlers_disconnect_by_func(self->controller, on_room_command, self);
	g_clear_object(&self->timeline);
	g_clear_object(&self->controller);
	g_clear_object(&self->rooms);
	if (self->held != NULL)
		g_signal_handlers_disconnect_by_data(self->held, self);
	g_clear_object(&self->held);
	g_clear_object(&self->dir_rooms);
	g_clear_object(&self->dir_cancel);
	g_clear_object(&self->login_cancel);
	g_clear_object(&self->login_account);
	g_clear_object(&self->login_hs);
	g_clear_object(&self->ov_pending_account);
	g_clear_pointer(&self->loop, g_main_loop_unref);
	self->app = NULL;
	return 0;
}

static void
lattice_tui_backend_finalize(
	GObject *object
){
	LatticeTuiBackend *self;

	self = LATTICE_TUI_BACKEND(object);
	g_free(self->status);
	g_free(self->room_id);
	g_free(self->thread_root);
	g_free(self->history_saved);
	g_string_free(self->filter, TRUE);
	g_string_free(self->line, TRUE);
	lattice_tui_wipe_string(self->login_pass);
	lattice_tui_wipe_string(self->pass1);
	lattice_tui_wipe_string(self->pass2);
	lattice_tui_wipe_string(self->lock_buf);
	lattice_tui_wipe_string(self->lock_buf2);
	g_string_free(self->lock_buf, TRUE);
	g_string_free(self->lock_buf2, TRUE);
	g_free(self->lock_error);
	g_clear_object(&self->spell);
	g_clear_object(&self->pushers);
	g_strfreev(self->mod_allow);
	g_strfreev(self->mod_deny);
	g_strfreev(self->mod_rooms);
	g_free(self->mod_version);
	g_free(self->pusher_url);
	g_strfreev(self->spell_suggest);
	g_string_free(self->login_pass, TRUE);
	g_string_free(self->pass1, TRUE);
	g_string_free(self->pass2, TRUE);
	g_string_free(self->login_server, TRUE);
	g_string_free(self->login_user, TRUE);
	g_string_free(self->ov_edit, TRUE);
	lattice_tui_query_free(self);
	g_free(self->reader_title);
	g_free(self->reader_text);
	lattice_tui_ai_free(self);
	g_free(self->cursor_id);
	g_free(self->cursor_start);
	g_free(self->anchor_id);
	if (self->paste != NULL)
		g_string_free(self->paste, TRUE);
	g_free(self->ov_status);
	g_free(self->ov_confirm);
	g_free(self->ov_pending_key);
	g_free(self->ov_pending_value);
	g_free(self->login_error);
	g_free(self->login_uri);
	g_free(self->pass_title);
	g_free(self->pass_description);
	g_free(self->pass_error);
	g_free(self->pending_room);
	g_ptr_array_unref(self->history);
	g_ptr_array_unref(self->images);
	if (self->pinned != NULL)
	{
		g_clear_signal_handler(&self->pinned_changed_id, self->pinned);
		g_clear_object(&self->pinned);
	}
	g_clear_object(&self->follow);
	g_clear_object(&self->completion);
	g_clear_object(&self->completion_items);
	G_OBJECT_CLASS(lattice_tui_backend_parent_class)->finalize(object);
}

static void
lattice_tui_backend_class_init(
	LatticeTuiBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_tui_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = tui_get_name;
	backend_class->get_description = tui_get_description;
	backend_class->is_available = tui_is_available;
	backend_class->run = tui_run;
}

static void
lattice_tui_backend_init(
	LatticeTuiBackend *self
){
	self->filter = g_string_new(NULL);
	self->line = g_string_new(NULL);
	self->ov_edit = g_string_new(NULL);
	self->login_server = g_string_new(NULL);
	self->login_user = g_string_new(NULL);
	self->login_pass = g_string_new(NULL);
	self->pass1 = g_string_new(NULL);
	self->pass2 = g_string_new(NULL);
	self->lock_buf = g_string_new(NULL);
	self->lock_buf2 = g_string_new(NULL);
	self->history = g_ptr_array_new_with_free_func(g_free);
	self->history_pos = -1;
	self->images = g_ptr_array_new_with_free_func(tui_image_free);
	self->completion = lattice_composer_completion_new();
	self->follow = lattice_follow_new();
	self->time_format = LATTICE_TIME_FORMAT_24H;
}

/**
 * lattice_tui_backend_new:
 *
 * Returns: (transfer full): the terminal frontend
 */
LatticeBackend *
lattice_tui_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_TUI_BACKEND, NULL);
}
