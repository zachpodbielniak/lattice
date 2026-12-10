/* lattice-tui-cursor.c - the message cursor of the vi normal mode (doom, vim)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * In normal mode (Esc), as in GTK (lattice-gtk-cursor.c):
 *
 *   j / k        the next / previous message (5k: five up)
 *   g g / G      the oldest loaded / the newest (and the bottom)
 *   l / h        into the selected message's thread (the thread view;
 *                j / k move in it) / back out to the room, its first
 *                message selected
 *   Esc          nothing selected (then what Esc did: leave a reply, an
 *                edit, a thread)
 *   J / K        the next / previous room (the arrows too)
 *
 * and on the selected message: r reply, t reply in thread, e edit (your
 * own), + react, p pin / unpin, f forward, s share, y copy as Markdown,
 * Y copy the link, v source, d d remove, Enter every action (the
 * message-actions list).  r and e with nothing selected act on the
 * newest, as before; y in an invited room accepts it, as before; Enter
 * with nothing selected starts typing, as before.
 *
 * The selection is a message (its event id, or a local echo's
 * transaction id); the transcript draws a bar beside its lines and keeps
 * it on screen (lattice_tui_timeline_draw()).  r, t and e work on the
 * composer shown (the room's or the thread's); the other actions are
 * liblattice's message-actions ("message-actions $event ACTION").
 */

#include "lattice-tui-private.h"

#include <string.h>

/* the message's key: its event id, or the transaction id of a local echo */
const gchar *
lattice_tui_cursor_key(
	LatticeTimelineItem *item
){
	return lattice_timeline_item_get_event_id(item) != NULL ? lattice_timeline_item_get_event_id(item)
	                                                        : lattice_timeline_item_get_txn_id(item);
}

/*
 * lattice_tui_cursor_selectable:
 *
 * Whether the cursor stops on @item: not a day divider, the unread
 * marker, a state change or a security notice.
 */
gboolean
lattice_tui_cursor_selectable(
	LatticeTimelineItem *item
){
	if (lattice_timeline_item_is_virtual(item) || lattice_tui_cursor_key(item) == NULL)
		return FALSE;
	switch (lattice_timeline_item_get_kind(item))
	{
	case LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER:
	case LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER:
	case LATTICE_TIMELINE_ITEM_KIND_STATE:
	case LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING:
		return FALSE;
	default:
		return TRUE;
	}
}

/* where @key is in the transcript shown, or -1 */
static gint
position_of(
	LatticeTuiBackend *self,
	const gchar       *key
){
	GListModel *list = self->timeline != NULL ? G_LIST_MODEL(self->timeline) : NULL;
	guint i;

	if (list == NULL || key == NULL)
		return -1;
	for (i = g_list_model_get_n_items(list); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i - 1);

		if (g_strcmp0(lattice_tui_cursor_key(item), key) == 0)
			return (gint)(i - 1);
	}
	return -1;
}

/* the selectable position nearest @from, looking toward @dir first, or -1 */
static gint
nearest(
	GListModel *list,
	gint        n,
	gint        from,
	gint        dir
){
	gint pass;

	for (pass = 0; pass < 2; pass++, dir = -dir)
	{
		gint at;

		for (at = from; at >= 0 && at < n; at += dir)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)at);

			if (lattice_tui_cursor_selectable(item))
				return at;
		}
	}
	return -1;
}

/* @position selected; the next draw brings it on screen */
static void
select_position(
	LatticeTuiBackend *self,
	gint               position
){
	GListModel *list = G_LIST_MODEL(self->timeline);
	g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)position);
	gboolean last = TRUE;
	guint i;

	if (item == NULL)
		return;
	g_free(self->cursor_id);
	self->cursor_id = g_strdup(lattice_tui_cursor_key(item));
	for (i = (guint)position + 1; last && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) after = g_list_model_get_item(list, i);

		last = !lattice_tui_cursor_selectable(after);
	}
	/* the newest: the bottom, where new messages are followed again */
	if (last)
		lattice_tui_timeline_bottom(self);
	self->cursor_reveal = !last;
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_cursor_move:
 *
 * The selection @count messages down (positive) or up.  Nothing selected:
 * the first step selects the lowest message on screen.
 */
void
lattice_tui_cursor_move(
	LatticeTuiBackend *self,
	gint               count
){
	GListModel *list;
	gint n;
	gint position;
	gint left = ABS(count);
	gint step = count >= 0 ? 1 : -1;

	if (self->timeline == NULL)
		return;
	list = G_LIST_MODEL(self->timeline);
	n = (gint)g_list_model_get_n_items(list);
	if (n == 0)
		return;
	position = position_of(self, self->cursor_id);
	if (position < 0)
	{
		gint start = position_of(self, self->cursor_start);

		position = nearest(list, n, start >= 0 ? start : n - 1, step);
		if (position < 0)
			return;
		left = MAX(left - 1, 0);
	}
	while (left > 0)
	{
		gint at = position + step;

		while (at >= 0 && at < n)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)at);

			if (lattice_tui_cursor_selectable(item))
				break;
			at += step;
		}
		if (at < 0 || at >= n)
			break;
		position = at;
		left--;
	}
	select_position(self, position);
}

/* g g (@newest FALSE) and G */
void
lattice_tui_cursor_ends(
	LatticeTuiBackend *self,
	gboolean           newest
){
	GListModel *list;
	gint n;
	gint at;

	if (self->timeline == NULL)
		return;
	list = G_LIST_MODEL(self->timeline);
	n = (gint)g_list_model_get_n_items(list);
	at = nearest(list, n, newest ? n - 1 : 0, newest ? -1 : 1);
	if (at >= 0)
		select_position(self, at);
	if (newest)
		lattice_tui_timeline_bottom(self);
}

/* nothing selected */
void
lattice_tui_cursor_clear(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->cursor_id, g_free);
	self->cursor_reveal = FALSE;
	lattice_tui_queue_redraw(self);
}

/* the selected message, or NULL (transfer none: the model keeps it) */
static LatticeTimelineItem *
cursor_item(
	LatticeTuiBackend *self
){
	gint position = position_of(self, self->cursor_id);
	LatticeTimelineItem *item;

	if (position < 0)
		return NULL;
	item = g_list_model_get_item(G_LIST_MODEL(self->timeline), (guint)position);
	g_object_unref(item);
	return item;
}

/* l: the selected message's thread, its first message selected */
static void
enter_thread(
	LatticeTuiBackend *self
){
	LatticeTimelineItem *item = cursor_item(self);
	g_autofree gchar *room_id = NULL;
	g_autofree gchar *root = NULL;

	if (item == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "select a message first (j / k)");
		return;
	}
	if (self->thread_root != NULL)
		return;
	if (lattice_timeline_item_get_thread_root(item) != NULL)
		root = g_strdup(lattice_timeline_item_get_thread_root(item));
	else if (lattice_timeline_item_get_thread(item) != NULL)
		root = g_strdup(lattice_timeline_item_get_event_id(item));
	if (root == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "no thread on this message (t replies in a thread)");
		return;
	}
	room_id = g_strdup(self->room_id);
	lattice_tui_open_thread(self, room_id, root);
	if (g_strcmp0(self->thread_root, root) != 0)
		return;
	lattice_tui_cursor_ends(self, FALSE);
	lattice_minibuffer_message(self->minibuffer, "thread: j / k move, h back to the room");
}

/* h: back to the room, the thread's first message selected */
static void
leave_thread(
	LatticeTuiBackend *self
){
	g_autofree gchar *room_id = NULL;
	g_autofree gchar *root = NULL;
	gint at;

	if (self->thread_root == NULL)
		return;
	room_id = g_strdup(self->room_id);
	root = g_strdup(self->thread_root);
	lattice_tui_open_room(self, room_id);
	at = position_of(self, root);
	if (at >= 0)
		select_position(self, at);
}

/* liblattice's message-actions, at once: "$event ACTION" */
static void
library_action(
	LatticeTuiBackend *self,
	LatticeTimelineItem *item,
	const gchar       *action
){
	g_autofree gchar *line = NULL;

	if (lattice_timeline_item_get_event_id(item) == NULL || lattice_timeline_item_get_event_id(item)[0] != '$')
	{
		lattice_minibuffer_message(self->minibuffer, "this message is not sent yet");
		return;
	}
	line = action != NULL ? g_strdup_printf("message-actions %s %s", lattice_timeline_item_get_event_id(item), action)
	                      : g_strdup_printf("message-actions %s", lattice_timeline_item_get_event_id(item));
	lattice_commands_set_room_id(self->commands, self->room_id);
	lattice_commands_run(self->commands, line);
}

/* ── the commands ────────────────────────────────────────────────────── */

#define BACKEND(c) ((LatticeTuiBackend *)g_object_get_data(G_OBJECT(c), "lattice-backend"))

static void
cmd_select(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);
	const gchar *how = user_data;
	gint count = argument != NULL ? (gint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 9999) : 1;

	if (self == NULL)
		return;
	if (strcmp(how, "next") == 0)
		lattice_tui_cursor_move(self, count);
	else if (strcmp(how, "previous") == 0)
		lattice_tui_cursor_move(self, -count);
	else if (strcmp(how, "first") == 0)
		lattice_tui_cursor_ends(self, FALSE);
	else if (strcmp(how, "last") == 0)
		lattice_tui_cursor_ends(self, TRUE);
	else if (strcmp(how, "none") == 0)
	{
		/* the selection first; then what Esc did before */
		if (self->cursor_id != NULL)
			lattice_tui_cursor_clear(self);
		else
			lattice_tui_cancel_mode(self);
	}
	else if (strcmp(how, "thread-enter") == 0)
		enter_thread(self);
	else if (strcmp(how, "thread-leave") == 0)
		leave_thread(self);
}

static void
cmd_on_message(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);
	const gchar *action = user_data;
	LatticeTimelineItem *item;

	(void)argument;
	if (self == NULL)
		return;
	/* y in an invited room accepts the invitation, as it always did */
	if (strcmp(action, "copy-markdown") == 0 && lattice_tui_answer_invite(self, TRUE))
		return;
	item = cursor_item(self);
	if (item == NULL)
	{
		if (strcmp(action, "reply") == 0)
			lattice_tui_reply_newest(self);
		else if (strcmp(action, "edit") == 0)
			lattice_tui_edit_last(self);
		else if (strcmp(action, "menu") == 0)
		{
			/* Enter with nothing selected: typing, as before */
			if (self->controller != NULL || lattice_app_get_active_account(self->app) != NULL)
				self->mode = TUI_MODE_INSERT;
		}
		else
			lattice_minibuffer_message(self->minibuffer, "select a message first (j / k)");
		return;
	}
	/* the composer shown (the room's, or the thread's in a thread view) */
	if (strcmp(action, "reply") == 0)
	{
		if (self->controller == NULL || !lattice_chat_controller_can_reply(self->controller, item))
		{
			lattice_minibuffer_message(self->minibuffer, "this message cannot be replied to");
			return;
		}
		lattice_chat_controller_set_reply_to(self->controller, lattice_timeline_item_get_event_id(item));
		self->mode = TUI_MODE_INSERT;
	}
	else if (strcmp(action, "edit") == 0)
	{
		g_autofree gchar *text = NULL;

		if (self->controller == NULL || !lattice_chat_controller_can_edit(self->controller, item) ||
		    !lattice_chat_controller_start_edit(self->controller, lattice_timeline_item_get_event_id(item), &text))
		{
			lattice_minibuffer_message(self->minibuffer, "only your own messages can be edited");
			return;
		}
		lattice_tui_composer_set_text(self, text != NULL ? text : "");
		self->mode = TUI_MODE_INSERT;
	}
	else if (strcmp(action, "thread") == 0)
	{
		g_autofree gchar *room_id = g_strdup(self->room_id);
		g_autofree gchar *root = NULL;

		/* in a thread already: its composer replies in it */
		if (self->thread_root == NULL)
		{
			root = g_strdup(lattice_timeline_item_get_thread_root(item) != NULL
			                ? lattice_timeline_item_get_thread_root(item) : lattice_timeline_item_get_event_id(item));
			lattice_tui_open_thread(self, room_id, root);
			if (self->thread_root == NULL)
				return;
		}
		self->mode = TUI_MODE_INSERT;
	}
	else if (strcmp(action, "menu") == 0)
		library_action(self, item, NULL);
	else
		library_action(self, item, action);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_cursor_register:
 *
 * The cursor's commands (the backend is the registry's "lattice-backend").
 */
void
lattice_tui_cursor_register(
	LatticeTuiBackend *self
){
	static const struct
	{
		const gchar *name;
		const gchar *help;
		gboolean     select;
		const gchar *what;
	} commands[] = {
		{ "select-next", "Select the next message (j; 5j: five)", TRUE, "next" },
		{ "select-previous", "Select the previous message (k; 5k: five)", TRUE, "previous" },
		{ "select-first", "Select the oldest message loaded (g g)", TRUE, "first" },
		{ "select-last", "Select the newest message, at the bottom (G)", TRUE, "last" },
		{ "select-none", "No message selected (then: leave a reply, an edit, a thread)", TRUE, "none" },
		{ "thread-enter", "Into the selected message's thread (l)", TRUE, "thread-enter" },
		{ "thread-leave", "Out of the thread, back to the room (h)", TRUE, "thread-leave" },
		{ "message-reply", "Reply to the selected message (else the newest)", FALSE, "reply" },
		{ "message-thread", "Reply in the selected message's thread", FALSE, "thread" },
		{ "message-edit", "Edit the selected message (yours; else your newest)", FALSE, "edit" },
		{ "message-react", "React to the selected message", FALSE, "react" },
		{ "message-pin", "Pin or unpin the selected message", FALSE, "toggle-pin" },
		{ "message-forward", "Forward the selected message", FALSE, "forward" },
		{ "message-share", "Share the selected message (link, QR code)", FALSE, "share" },
		{ "message-copy", "Copy the selected message as Markdown", FALSE, "copy-markdown" },
		{ "message-copy-plain", "Copy the selected message as plain text", FALSE, "copy-plain" },
		{ "message-copy-org", "Copy the selected message as org", FALSE, "copy-org" },
		{ "message-copy-link", "Copy a link to the selected message", FALSE, "copy-link" },
		{ "message-source", "The selected message's source", FALSE, "source" },
		{ "message-remove", "Remove the selected message (with a reason)", FALSE, "remove" },
		{ "message-menu", "Every action on the selected message (Enter)", FALSE, "menu" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(commands); i++)
		lattice_commands_register(self->commands, commands[i].name, commands[i].help,
		                          commands[i].select ? cmd_select : cmd_on_message, (gpointer)commands[i].what, NULL);
}

/*
 * lattice_tui_cursor_bind_keys:
 *
 * (doom, vim) the cursor's keys in normal mode: before keys.bindings,
 * which may change any of them.
 */
void
lattice_tui_cursor_bind_keys(
	LatticeTuiBackend *self
){
	static const struct
	{
		const gchar *keys;
		const gchar *command;
	} keys[] = {
		{ "j", "select-next" },        { "k", "select-previous" },       { "g g", "select-first" },
		{ "G", "select-last" },        { "ESC", "select-none" },         { "l", "thread-enter" },
		{ "h", "thread-leave" },       { "J", "next-room" },             { "K", "previous-room" },
		{ "r", "message-reply" },      { "t", "message-thread" },        { "e", "message-edit" },
		{ "+", "message-react" },      { "p", "message-pin" },           { "f", "message-forward" },
		{ "s", "message-share" },      { "y", "message-copy" },          { "Y", "message-copy-link" },
		{ "v", "message-source" },     { "d d", "message-remove" },      { "RET", "message-menu" },
	};
	guint i;

	if (lattice_keymap_get_profile(self->keymap) == LATTICE_KEYMAP_PROFILE_EMACS)
		return;
	for (i = 0; i < G_N_ELEMENTS(keys); i++)
		lattice_keymap_bind(self->keymap, LATTICE_KEYMAP_STATE_NORMAL, keys[i].keys, keys[i].command, NULL);
}
