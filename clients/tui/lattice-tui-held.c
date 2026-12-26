/* lattice-tui-held.c - messages an earlier run did not send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What waited to be sent when lattice ended is kept, and goes out only
 * when the user says so (docs/frontends/held-messages.org).  A moment
 * after the start this list opens by itself, once for an account, when
 * nothing else has the keys; M-x held-messages opens it again.  One row
 * for each room: s sends its messages, x discards them (asked first),
 * Enter goes to the room, where each one is marked and can be sent or
 * discarded alone.
 *
 * Sending asks the room's unverified-session gate again: its question is
 * the same "send anyway" as for a new message, in that room.
 */

#include "lattice-tui-private.h"

/* the rooms with held messages of the active account, or NULL (demo) */
static GListModel *
held_rooms(
	LatticeTuiBackend *self
){
	LatticeAccount *account = self->app != NULL ? lattice_app_get_active_account(self->app) : NULL;

	return account != NULL ? lattice_account_get_held_rooms(account) : NULL;
}

static guint
held_count(
	LatticeTuiBackend *self
){
	GListModel *rooms = held_rooms(self);

	return rooms != NULL ? g_list_model_get_n_items(rooms) : 0;
}

static void
set_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	if (self->overlay == TUI_OVERLAY_HELD)
	{
		g_free(self->ov_status);
		self->ov_status = g_strdup(text);
	}
	else
		lattice_tui_set_status(self, text);
	lattice_tui_queue_redraw(self);
}

/* the rooms are known, or one was sent or discarded */
static void
on_held_changed(
	GListModel *rooms,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeTuiBackend *self = user_data;

	(void)position;
	(void)removed;
	/* a pending question was about a row that may be another one now */
	if (self->overlay == TUI_OVERLAY_HELD)
		g_clear_pointer(&self->ov_confirm, g_free);
	if (added > 0 && !self->held_told && g_list_model_get_n_items(rooms) > 0)
	{
		self->held_told = TRUE;
		self->held_pending = TRUE;
		if (self->overlay == TUI_OVERLAY_NONE && lattice_tui_can_interrupt(self))
			lattice_tui_held_poll(self);
		else
			lattice_tui_set_status(self, "Messages of an earlier run were not sent: M-x held-messages");
	}
	lattice_tui_queue_redraw(self);
}

/**
 * lattice_tui_held_follow:
 * @self: the backend
 *
 * Follows the active account's held messages (none without an account).
 */
void
lattice_tui_held_follow(
	LatticeTuiBackend *self
){
	GListModel *rooms = held_rooms(self);

	if (rooms == self->held)
		return;
	if (self->held != NULL)
		g_signal_handlers_disconnect_by_func(self->held, on_held_changed, self);
	g_clear_object(&self->held);
	self->held_pending = FALSE;
	self->held_told = FALSE;
	lattice_tui_overlay_dismiss(self, TUI_OVERLAY_HELD);
	if (rooms == NULL)
		return;
	self->held = g_object_ref(rooms);
	g_signal_connect(rooms, "items-changed", G_CALLBACK(on_held_changed), self);
	if (g_list_model_get_n_items(rooms) > 0)
		on_held_changed(rooms, 0, 0, g_list_model_get_n_items(rooms), self);
}

/**
 * lattice_tui_held_poll:
 * @self: the backend
 *
 * Opens the list that waited for the user to be done.
 */
void
lattice_tui_held_poll(
	LatticeTuiBackend *self
){
	if (!self->held_pending)
		return;
	if (held_count(self) == 0)
	{
		self->held_pending = FALSE;
		return;
	}
	if (self->overlay != TUI_OVERLAY_NONE || !lattice_tui_can_interrupt(self))
		return;
	lattice_tui_held_open(self);
	self->held_shown_at = g_get_monotonic_time();
}

/**
 * lattice_tui_held_open:
 * @self: the backend
 *
 * The rooms with messages an earlier run did not send.
 */
void
lattice_tui_held_open(
	LatticeTuiBackend *self
){
	self->held_pending = FALSE;
	self->held_shown_at = 0;
	if (held_count(self) == 0)
	{
		lattice_tui_set_status(self, "No messages wait from an earlier run");
		return;
	}
	lattice_tui_overlay_open(self, TUI_OVERLAY_HELD);
}

void
lattice_tui_held_draw(
	LatticeTuiBackend *self
){
	GListModel *rooms = held_rooms(self);
	gint n = (gint)held_count(self);
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint visible;
	gint i;

	w = 90;
	h = MIN(self->rows - 2, MAX(12, n * 2 + 9));
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Messages that were not sent");
	row = lattice_tui_draw_rows(y + 2, x + 2, w - 4, 2, "They wait since an earlier run. Nothing is sent unless you say so.",
	                            A_NORMAL, PAIR_POPUP_DIM) + 1;
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX(0, n - 1));
	/* two lines for each room, the selected one in view */
	visible = MAX(1, (y + h - 3 - row) / 2);
	self->ov_top = CLAMP(self->ov_top, MAX(0, self->ov_sel - visible + 1), self->ov_sel);
	if (n == 0)
		lattice_tui_draw_text(row, x + 2, w - 4, "None are left.", A_NORMAL, PAIR_POPUP);
	for (i = self->ov_top; i < n && i < self->ov_top + visible; i++, row += 2)
	{
		g_autoptr(LatticeHeldRoom) held = g_list_model_get_item(rooms, (guint)i);
		const gchar *room_id = lattice_held_room_get_room_id(held);
		LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, room_id);
		g_autofree gchar *text = lattice_held_room_describe(held);
		gboolean sel = (i == self->ov_sel);
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		lattice_tui_fill(row, x + 1, 1, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, w - 4, item != NULL ? lattice_room_list_item_get_name(item) : room_id, A_BOLD,
		                      pair);
		lattice_tui_draw_text(row + 1, x + 4, w - 6, text, A_NORMAL,
		                      lattice_held_room_get_n_maybe_sent(held) > 0 ? PAIR_WARNING : PAIR_POPUP_DIM);
	}
	if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_ACCENT);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "j/k move \xc2\xb7 s send \xc2\xb7 x discard \xc2\xb7 Enter look at them \xc2\xb7 Esc later", A_NORMAL,
	                      PAIR_POPUP_DIM);
}

static void held_send(LatticeTuiBackend *self, const gchar *room_id);

/* "Send anyway" (TuiSendAgain): this room's held messages. */
static void
held_send_again(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	(void)controller;
	held_send(self, data);
}

/* Sends what is held in @room_id; its unverified sessions are asked about
 * in the room itself, so the user sees where it goes. */
static void
held_send(
	LatticeTuiBackend *self,
	const gchar       *room_id
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	g_autoptr(GError) error = NULL;

	if (account == NULL)
		return;
	if (lattice_account_send_held(account, room_id, &error))
	{
		set_status(self, "Sending what waited");
		if (self->overlay == TUI_OVERLAY_HELD && held_count(self) == 0)
			lattice_tui_overlay_close(self);
		return;
	}
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		set_status(self, error != NULL ? error->message : "Nothing was sent");
		return;
	}
	if (self->overlay == TUI_OVERLAY_HELD)
		lattice_tui_overlay_close(self);
	lattice_tui_open_room(self, room_id);
	if (self->controller != NULL && g_strcmp0(self->room_id, room_id) == 0)
		lattice_tui_send_confirm_ask(self, self->controller, error->message, FALSE, held_send_again,
		                             g_strdup(room_id), g_free);
	else
		set_status(self, error->message);
}

gboolean
lattice_tui_held_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	GListModel *rooms = held_rooms(self);
	gint n = (gint)held_count(self);
	g_autoptr(LatticeHeldRoom) held = NULL;
	g_autoptr(GError) error = NULL;

	/* it opened by itself: a key on its way was for something else */
	if (self->held_shown_at != 0)
	{
		if (g_get_monotonic_time() - self->held_shown_at < TUI_GRACE_USEC)
			return TRUE;
		self->held_shown_at = 0;
	}
	if (rooms != NULL && self->ov_sel >= 0 && self->ov_sel < n)
		held = g_list_model_get_item(rooms, (guint)self->ov_sel);
	g_clear_pointer(&self->ov_status, g_free);
	if (self->ov_confirm != NULL)
	{
		g_clear_pointer(&self->ov_confirm, g_free);
		if (!function_key && (ch == 'y' || ch == 'Y') && held != NULL)
		{
			if (lattice_account_discard_held(lattice_app_get_active_account(self->app),
			                                 lattice_held_room_get_room_id(held), &error))
				set_status(self, "Discarded");
			else
				set_status(self, error != NULL ? error->message : "Nothing was discarded");
			if (held_count(self) == 0)
				lattice_tui_overlay_close(self);
		}
		else
			set_status(self, "Nothing changed");
		return TRUE;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
		lattice_tui_overlay_close(self);
	else if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(0, n - 1));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (held == NULL)
		return TRUE;
	else if (!function_key && ch == 's')
		held_send(self, lattice_held_room_get_room_id(held));
	else if (!function_key && ch == 'x')
		self->ov_confirm = g_strdup("Discard this room's messages for good? (y/n)");
	else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
	{
		lattice_tui_overlay_close(self);
		lattice_tui_open_room(self, lattice_held_room_get_room_id(held));
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
