/* lattice-tui-threads.c - the open room's threads in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * T (Alt+T in the emacs keymap) or /threads lists the open room's
 * threads (lattice_app_get_threads(): newest activity first, with who
 * started it, the root's first line, the summary and unread counts);
 * Enter opens one in the main pane (lattice_tui_open_thread(): the thread
 * view as transcript, the composer sending thread replies), Esc there
 * goes back to the room.  /thread replies in a thread on the newest
 * message from someone else (or on the thread a reply belongs to).
 * Everything drawn is plain text from the library.
 */

#include "lattice-tui-private.h"

#include <string.h>

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

/* The open room's thread list, or NULL. */
static GListModel *
threads_of(
	LatticeTuiBackend *self
){
	return (self->room_id != NULL) ? lattice_app_get_threads(self->app, self->room_id) : NULL;
}

/* T: the open room's threads. */
void
lattice_tui_threads_open(
	LatticeTuiBackend *self
){
	if (self->room_id == NULL)
	{
		lattice_tui_set_status(self, "open a room first");
		return;
	}
	lattice_app_refresh_threads(self->app, self->room_id);
	lattice_tui_overlay_open(self, TUI_OVERLAY_THREADS);
}

void
lattice_tui_threads_draw(
	LatticeTuiBackend *self
){
	GListModel *threads;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint n;
	gint i;
	gint per;

	w = 96;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Threads");
	threads = threads_of(self);
	n = (threads != NULL) ? (gint)g_list_model_get_n_items(threads) : 0;
	if (n == 0)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "No threads in this room yet.", A_NORMAL, PAIR_POPUP);
		lattice_tui_draw_text(y + 4, x + 2, w - 4, "/thread replies in a thread on the newest message.", A_NORMAL,
		                      PAIR_POPUP_DIM);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Esc close", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	self->ov_sel = CLAMP(self->ov_sel, 0, n - 1);
	per = 3;
	/* keep the selection on screen */
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	while ((self->ov_sel - self->ov_top + 1) * per > h - 5)
		self->ov_top++;
	row = y + 2;
	for (i = self->ov_top; i < n && row + per <= y + h - 3; i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, (guint)i);
		g_autofree gchar *summary = lattice_thread_describe(thread);
		gboolean sel = (i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;
		const gchar *who = lattice_thread_get_root_sender(thread);
		gint right;

		lattice_tui_fill(row, x + 1, per - 1, w - 2, pair);
		right = 0;
		if (lattice_thread_get_unread_count(thread) > 0)
		{
			g_autofree gchar *badge = g_strdup_printf(" %u ", lattice_thread_get_unread_count(thread));

			right = lattice_tui_text_width(badge);
			lattice_tui_draw_text(row, x + w - 2 - right, right, badge, A_BOLD,
			                      lattice_thread_get_highlight_count(thread) > 0 ? PAIR_BADGE_HIGHLIGHT
			                                                                     : PAIR_BADGE);
		}
		lattice_tui_draw_text(row, x + 2, w - 6 - right, lattice_thread_get_root_preview(thread) != NULL
		                                                 ? lattice_thread_get_root_preview(thread)
		                                                 : (who != NULL ? who : "Thread"),
		                      A_BOLD, pair);
		lattice_tui_draw_text(row + 1, x + 4, w - 6, summary, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
		row += per;
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "j/k move \xc2\xb7 Enter open the thread \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

gboolean
lattice_tui_threads_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	GListModel *threads;
	gint n;

	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	threads = threads_of(self);
	n = (threads != NULL) ? (gint)g_list_model_get_n_items(threads) : 0;
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(n - 1, 0));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (is_enter(ch, function_key) && n > 0)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, (guint)CLAMP(self->ov_sel, 0, n - 1));
		g_autofree gchar *room_id = g_strdup(lattice_thread_get_room_id(thread));
		g_autofree gchar *root_id = g_strdup(lattice_thread_get_root_id(thread));

		lattice_tui_overlay_close(self);
		lattice_tui_open_thread(self, room_id, root_id);
		return TRUE;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/*
 * newest_root:
 *
 * The message /thread replies on: the newest one from someone else with
 * an event id (a reply already in a thread means that thread).
 */
static gchar *
newest_root(
	LatticeTuiBackend *self
){
	GListModel *list;
	guint i;

	list = G_LIST_MODEL(self->timeline);
	for (i = g_list_model_get_n_items(list); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i - 1);
		LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

		if (lattice_timeline_item_get_event_id(item) == NULL || lattice_timeline_item_is_virtual(item) ||
		    lattice_timeline_item_get_is_own(item) || kind == LATTICE_TIMELINE_ITEM_KIND_STATE ||
		    kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			continue;
		if (lattice_timeline_item_get_thread_root(item) != NULL)
			return g_strdup(lattice_timeline_item_get_thread_root(item));
		return g_strdup(lattice_timeline_item_get_event_id(item));
	}
	return NULL;
}

/*
 * lattice_tui_thread_command:
 *
 * /threads (the list) and /thread (reply in a thread on the newest
 * message from someone else); TRUE when @command was one of them.
 */
gboolean
lattice_tui_thread_command(
	LatticeTuiBackend *self,
	const gchar       *command,
	const gchar       *argument
){
	g_autofree gchar *root = NULL;
	g_autofree gchar *room_id = NULL;

	(void)argument;
	if (g_strcmp0(command, "threads") == 0)
	{
		lattice_tui_threads_open(self);
		return TRUE;
	}
	if (g_strcmp0(command, "thread") != 0)
		return FALSE;
	if (self->thread_root != NULL)
	{
		lattice_tui_set_status(self, "already in a thread (Esc goes back to the room)");
		return TRUE;
	}
	root = (self->timeline != NULL) ? newest_root(self) : NULL;
	if (root == NULL)
	{
		lattice_tui_set_status(self, "no message to reply to in a thread");
		return TRUE;
	}
	room_id = g_strdup(self->room_id);
	lattice_tui_open_thread(self, room_id, root);
	return TRUE;
}
