/* lattice-lrg-actions.c - choosing a message and doing something with it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Three ways to one set of actions:
 *
 *   the cursor   j / k and friends in the modal key maps, then one key
 *   the toolbar  beside the message under the pointer (or the cursor)
 *   the menu     a right click, RET, or the toolbar's last button
 *
 * Which actions a message has, and what each one does, is liblattice's:
 * lattice_commands_message_actions() lists them and the command
 * "message-actions EVENT ACTION" runs them, so permissions, confirmations
 * and the daemon are the same as in every other frontend.  Only what works
 * on the composer shown (reply and edit in an open thread) is done here,
 * because the command would use the room's.
 *
 * The cursor is a message's key, never a row: rows are recycled.  The menu
 * keeps an event id, and looks the message up again when an action is
 * chosen: it may have been removed meanwhile.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define MENU_WIDTH (268.0f)
#define MENU_ROW   (30.0f)
#define MENU_PAD   (7.0f)

/* The open menu; there is one, kept on the menu's view. */
typedef struct
{
	gchar     *room_id;
	gchar     *key;       /* of the message */
	GPtrArray *actions;   /* LatticeCandidate */
	gfloat     x;         /* where it was asked for, window coordinates */
	gfloat     y;
	gint       selected;
	guint      first;     /* first action shown, in a window too low for all */
	LrgSpring  open;
} Menu;

static void
menu_free(
	gpointer data
){
	Menu *m = data;

	g_free(m->room_id);
	g_free(m->key);
	g_clear_pointer(&m->actions, g_ptr_array_unref);
	g_free(m);
}

/* ── the cursor ───────────────────────────────────────────────────────── */

/* The selected message, or NULL.  The model keeps it. */
LatticeTimelineItem *
lattice_lrg_cursor_item(
	LatticeLrgBackend *self
){
	gint position = self->pane->timeline != NULL
	                ? lattice_timeline_cursor_find(G_LIST_MODEL(self->pane->timeline), self->pane->cursor_id) : -1;
	LatticeTimelineItem *item;

	if (position < 0)
		return NULL;
	item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), (guint)position);
	g_object_unref(item);
	return item;
}

/* Whether the row at @position can be read without scrolling. */
static gboolean
row_on_screen(
	LatticeLrgBackend *self,
	guint              position
){
	LrgWidget *list = LRG_WIDGET(self->pane->timeline_list);
	LrgWidget *row = lrg_flow_list_get_row(self->pane->timeline_list, position);
	gfloat top;
	gfloat bottom;

	if (row == NULL || !lrg_widget_get_visible(row))
		return FALSE;
	top = lrg_widget_get_world_y(row) - lrg_widget_get_world_y(list);
	bottom = top + lrg_widget_get_height(row);
	return top >= -1.0f && bottom <= lrg_widget_get_height(list) + 1.0f;
}

/* The lowest message that is wholly on screen: the one being read. */
static gint
reading(
	LatticeLrgBackend *self
){
	guint first;
	guint last;
	guint i;

	if (!lrg_flow_list_get_visible_range(self->pane->timeline_list, &first, &last))
		return -1;
	for (i = last + 1; i > first; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), i - 1);

		if (item != NULL && lattice_timeline_cursor_accepts(item) && row_on_screen(self, i - 1))
			return (gint)(i - 1);
	}
	return (gint)last;
}

static void
select_position(
	LatticeLrgBackend *self,
	gint               position
){
	GListModel *list = G_LIST_MODEL(self->pane->timeline);
	g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)position);
	gint before = lattice_timeline_cursor_find(list, self->pane->cursor_id);

	if (item == NULL)
		return;
	g_free(self->pane->cursor_id);
	self->pane->cursor_id = g_strdup(lattice_timeline_cursor_key(item));
	/* the newest: the bottom, where new messages are followed again */
	if (position == lattice_timeline_cursor_end(list, TRUE))
		lrg_flow_list_scroll_to_end(self->pane->timeline_list, TRUE);
	else if (!row_on_screen(self, (guint)position))
		lrg_flow_list_scroll_to(self->pane->timeline_list, (guint)position,
		                        before >= 0 && position < before ? 0.15f : 0.85f, TRUE);
	lattice_lrg_wake(self);
}

void
lattice_lrg_cursor_move(
	LatticeLrgBackend *self,
	gint               count
){
	gint position;

	if (self->pane->timeline == NULL)
		return;
	position = lattice_timeline_cursor_find(G_LIST_MODEL(self->pane->timeline), self->pane->cursor_id);
	position = lattice_timeline_cursor_step(G_LIST_MODEL(self->pane->timeline), position,
	                                        position < 0 ? reading(self) : -1, count);
	if (position >= 0)
		select_position(self, position);
}

void
lattice_lrg_cursor_end(
	LatticeLrgBackend *self,
	gboolean           newest
){
	gint position;

	if (self->pane->timeline == NULL)
		return;
	position = lattice_timeline_cursor_end(G_LIST_MODEL(self->pane->timeline), newest);
	if (position >= 0)
		select_position(self, position);
}

void
lattice_lrg_cursor_clear(
	LatticeLrgBackend *self
){
	g_clear_pointer(&self->pane->cursor_id, g_free);
	lattice_lrg_wake(self);
}

/* l: the selected message's thread, its first message selected. */
static void
enter_thread(
	LatticeLrgBackend *self
){
	LatticeTimelineItem *item = lattice_lrg_cursor_item(self);
	g_autofree gchar *room = g_strdup(self->pane->room_id);
	g_autofree gchar *root = NULL;

	if (self->pane->thread_root != NULL)
		return;
	if (item == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "Select a message first (j / k)");
		return;
	}
	if (lattice_timeline_item_get_thread_root(item) != NULL)
		root = g_strdup(lattice_timeline_item_get_thread_root(item));
	else if (lattice_timeline_item_get_thread(item) != NULL)
		root = g_strdup(lattice_timeline_item_get_event_id(item));
	if (root == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "No thread on this message (t replies in a thread)");
		return;
	}
	lattice_lrg_open_thread(self, room, root);
	if (self->pane->thread_root == NULL)
		return;
	lrg_canvas_set_focused_widget(self->canvas, NULL);
	lattice_lrg_cursor_end(self, FALSE);
}

/*
 * lattice_lrg_leave_thread:
 *
 * Back to the room, its thread's first message selected when the cursor
 * was in use.  FALSE when no thread is open.
 */
gboolean
lattice_lrg_leave_thread(
	LatticeLrgBackend *self
){
	g_autofree gchar *room = g_strdup(self->pane->room_id);
	g_autofree gchar *root = g_strdup(self->pane->thread_root);
	gboolean selecting = self->pane->cursor_id != NULL;
	gint position;

	if (root == NULL)
		return FALSE;
	/* the room is beside it already: this pane has done its part */
	if (lattice_lrg_pane_showing(self, room, NULL) != NULL)
	{
		LatticeLrgPane *thread = self->pane;

		lattice_lrg_pane_focus(lattice_lrg_pane_showing(self, room, NULL));
		lattice_lrg_pane_close_later(thread);
	}
	else
		lattice_lrg_open_room(self, room);
	position = selecting && self->pane->timeline != NULL
	           ? lattice_timeline_cursor_find(G_LIST_MODEL(self->pane->timeline), root) : -1;
	if (position >= 0)
	{
		lrg_canvas_set_focused_widget(self->canvas, NULL);
		select_position(self, position);
	}
	return TRUE;
}

/* ── doing it ─────────────────────────────────────────────────────────── */

/* Whether the library offers @action for this message. */
static gboolean
offered(
	GPtrArray   *actions,
	const gchar *action
){
	guint i;

	for (i = 0; i < actions->len; i++)
		if (strcmp(lattice_candidate_get_value(g_ptr_array_index(actions, i)), action) == 0)
			return TRUE;
	return FALSE;
}

/* Why not, for the actions people try on the wrong message. */
static const gchar *
refusal(
	LatticeTimelineItem *item,
	const gchar         *action
){
	const gchar *id = lattice_timeline_item_get_event_id(item);

	if (id == NULL || id[0] != '$' || g_str_has_prefix(id, "$local."))
		return "This message has not been sent yet";
	if (strcmp(action, "edit") == 0)
		return "Only your own messages can be edited";
	if (strcmp(action, "pin") == 0 || strcmp(action, "unpin") == 0)
		return "You cannot pin messages in this room";
	if (strcmp(action, "remove") == 0)
		return "You cannot remove this message";
	if (strcmp(action, "forward") == 0)
		return "This message cannot be forwarded";
	return "That cannot be done with this message";
}

/*
 * lattice_lrg_message_action:
 *
 * Does one of lattice_commands_message_actions()'s actions with @item of
 * the open room or thread, or "toggle-pin" or "menu".
 */
void
lattice_lrg_message_action(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	const gchar         *action
){
	g_autoptr(LatticeTimelineItem) keep = g_object_ref(item);
	g_autoptr(GPtrArray) actions = NULL;
	g_autofree gchar *id = g_strdup(lattice_timeline_item_get_event_id(item));
	g_autofree gchar *line = NULL;

	if (self->pane->controller == NULL || lattice_lrg_is_locked(self))
		return;
	if (strcmp(action, "copy-picture") == 0)
	{
		if (lattice_lrg_is_picture(item))
			lattice_lrg_media_copy(self, lattice_timeline_item_get_media_mxc(item));
		return;
	}
	actions = lattice_commands_message_actions(self->commands, self->pane->room_id, item);
	if (strcmp(action, "toggle-pin") == 0)
		action = offered(actions, "unpin") ? "unpin" : "pin";
	if (!offered(actions, action))
	{
		lattice_minibuffer_message(self->minibuffer, refusal(item, action));
		return;
	}
	if (strcmp(action, "react") == 0)
	{
		lattice_lrg_open_picker(self, LATTICE_LRG_PICK_REACTION, id);
		return;
	}
	/* on the composer shown: a thread's has its own controller */
	if (strcmp(action, "reply") == 0)
	{
		/* from an edit to a reply: the edited text is not the answer */
		if (lattice_chat_controller_get_editing(self->pane->controller) != NULL)
			lattice_lrg_composer_leave_mode(self->pane);
		lattice_chat_controller_set_reply_to(self->pane->controller, id);
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
		lattice_lrg_composer_mode_changed(self->pane);
		return;
	}
	if (strcmp(action, "edit") == 0)
	{
		g_autofree gchar *text = NULL;

		if (!lattice_chat_controller_start_edit(self->pane->controller, id, &text))
		{
			lattice_minibuffer_message(self->minibuffer, "That message cannot be edited");
			return;
		}
		lattice_lrg_composer_begin_edit(self->pane, text != NULL ? text : "");
		return;
	}
	if (strcmp(action, "thread") == 0 && self->pane->thread_root != NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "You are in its thread");
		return;
	}
	line = g_strdup_printf("message-actions %s %s", id, action);
	(void)lattice_commands_run(self->commands, line);
	lattice_lrg_wake(self);
}

/* ── the menu ─────────────────────────────────────────────────────────── */

static LrgIcon
action_icon(
	const gchar *action
){
	static const struct { const gchar *action; LrgIcon icon; } icons[] = {
		{ "retry-decrypt", LRG_ICON_REFRESH }, { "react", LRG_ICON_HEART }, { "reply", LRG_ICON_ARROW_LEFT },
		{ "thread", LRG_ICON_MENU }, { "edit", LRG_ICON_EDIT }, { "pin", LRG_ICON_STAR_OUTLINE },
		{ "unpin", LRG_ICON_STAR }, { "forward", LRG_ICON_ARROW_RIGHT }, { "share", LRG_ICON_UPLOAD },
		{ "save", LRG_ICON_DOWNLOAD }, { "source", LRG_ICON_INFO }, { "report", LRG_ICON_WARNING }, { "remove", LRG_ICON_TRASH }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(icons); i++)
		if (strcmp(icons[i].action, action) == 0)
			return icons[i].icon;
	return g_str_has_prefix(action, "copy-") ? LRG_ICON_FILE : LRG_ICON_CHEVRON_RIGHT;
}

/* How many actions fit, and where the sheet goes. */
static guint
menu_place(
	LatticeLrgBackend *self,
	Menu              *m,
	gfloat             width,
	gfloat             height,
	gfloat            *x,
	gfloat            *y,
	gfloat            *h
){
	/* never under the title bar, which takes what is pressed there */
	gfloat over = lattice_lrg_frame_height(self) + 8.0f;
	guint fit = (guint)MAX(1.0f, floorf((height - over - 8.0f - MENU_PAD * 2.0f) / MENU_ROW));
	guint n = MIN(fit, m->actions->len);

	*h = (gfloat)n * MENU_ROW + MENU_PAD * 2.0f;
	*x = CLAMP(m->x, 8.0f, MAX(8.0f, width - MENU_WIDTH - 8.0f));
	*y = CLAMP(m->y, over, MAX(over, height - *h - 8.0f));
	return n;
}

static void
menu_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	Menu *m = view->data;
	gfloat left;
	gfloat top;
	gfloat h;
	guint n;
	guint i;

	if (m == NULL)
		return;
	n = menu_place(self, m, width, height, &left, &top, &h);
	left += x;
	top += y + (1.0f - m->open.value) * 10.0f;
	lattice_lrg_paint_sheet(self, list, left, top, MENU_WIDTH, h);
	for (i = 0; i < n && m->first + i < m->actions->len; i++)
	{
		const LatticeCandidate *c = g_ptr_array_index(m->actions, m->first + i);
		const gchar *action = lattice_candidate_get_value(c);
		gboolean bad = strcmp(action, "remove") == 0 || strcmp(action, "report") == 0;
		GrlColor fg = lattice_lrg_color(bad ? p->error : p->text, 1.0);
		gfloat at = top + MENU_PAD + (gfloat)i * MENU_ROW;

		if (lattice_lrg_view_hit(view, left + 5.0f, at, MENU_WIDTH - 10.0f, MENU_ROW, (gint)(m->first + i), NULL))
			m->selected = (gint)(m->first + i);
		lattice_lrg_paint_selection(self, list, left + 5.0f, at, MENU_WIDTH - 10.0f, MENU_ROW,
		                            m->selected == (gint)(m->first + i) ? 1.0 : 0.0);
		lrg_paint_list_icon(list, action_icon(action), left + 17.0f, at + 7.5f, 15.0f, 1.7f, &fg);
		lattice_lrg_paint_label(self, list, lattice_candidate_get_label(c), left + 44.0f, at + 6.5f, MENU_WIDTH - 60.0f,
		                        13.5f, LRG_FACE_REGULAR, &fg);
	}
}

static gboolean
menu_step(
	LatticeLrgView *view,
	gfloat          delta
){
	Menu *m = view->data;

	if (m == NULL)
		return FALSE;
	if (!view->lattice->effects.animations)
	{
		lrg_spring_snap(&m->open, 1.0f);
		return FALSE;
	}
	return lrg_spring_step(&m->open, delta);
}

/* Runs the action chosen, on the message as it is now. */
static void
menu_choose(
	LatticeLrgBackend *self,
	gint               index
){
	Menu *m = self->menu_view->data;
	g_autoptr(LatticeTimelineItem) item = NULL;
	g_autofree gchar *action = NULL;
	gint position;

	if (m == NULL || index < 0 || (guint)index >= m->actions->len)
		return;
	action = g_strdup(lattice_candidate_get_value(g_ptr_array_index(m->actions, index)));
	position = self->pane->timeline != NULL && g_strcmp0(m->room_id, self->pane->room_id) == 0
	           ? lattice_timeline_cursor_find(G_LIST_MODEL(self->pane->timeline), m->key) : -1;
	if (position >= 0)
		item = g_list_model_get_item(G_LIST_MODEL(self->pane->timeline), (guint)position);
	lattice_lrg_close_menu(self);
	if (item == NULL)
		lattice_minibuffer_message(self->minibuffer, "That message is gone");
	else
		lattice_lrg_message_action(self, item, action);
}

/* The menu takes the pointer everywhere: beside it, a press closes it. */
static gboolean
menu_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Menu *m = view->data;
	const LatticeLrgHit *hit;

	if (m == NULL)
		return FALSE;
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN &&
	    lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event)) == NULL)
	{
		lattice_lrg_close_menu(self);
		return TRUE;
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit != NULL)
		menu_choose(self, hit->id);
	return TRUE;
}

static const LatticeLrgViewFuncs menu_funcs = { NULL, NULL, menu_paint, NULL, menu_step, menu_event };

void
lattice_lrg_actions_build(
	LatticeLrgBackend *self
){
	self->menu_view = lattice_lrg_view_new(self, &menu_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->menu_view));
	g_object_unref(self->menu_view);
	lrg_widget_set_visible(LRG_WIDGET(self->menu_view), FALSE);
}

gboolean
lattice_lrg_menu_is_open(
	LatticeLrgBackend *self
){
	return self->menu_view != NULL && self->menu_view->data != NULL;
}

void
lattice_lrg_close_menu(
	LatticeLrgBackend *self
){
	if (!lattice_lrg_menu_is_open(self))
		return;
	menu_free(g_steal_pointer(&self->menu_view->data));
	lrg_widget_set_visible(LRG_WIDGET(self->menu_view), FALSE);
	lattice_lrg_wake(self);
}

/* Opens @item's menu with its corner at a point of the window. */
void
lattice_lrg_open_menu(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item,
	gfloat               x,
	gfloat               y
){
	g_autoptr(GPtrArray) actions = NULL;
	Menu *m;

	lattice_lrg_close_menu(self);
	if (self->pane->controller == NULL || lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self))
		return;
	actions = lattice_commands_message_actions(self->commands, self->pane->room_id, item);
	if (actions->len == 0)
		return;
	/* the clipboard is the frontend's; beside saving it */
	if (lattice_lrg_is_picture(item))
	{
		guint at;

		for (at = 0; at < actions->len; at++)
			if (strcmp(lattice_candidate_get_value(g_ptr_array_index(actions, at)), "save") == 0)
				break;
		g_ptr_array_insert(actions, (gint)at, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Copy the picture", NULL, "copy-picture"));
	}
	m = g_new0(Menu, 1);
	m->room_id = g_strdup(self->pane->room_id);
	m->key = g_strdup(lattice_timeline_cursor_key(item));
	m->actions = g_steal_pointer(&actions);
	m->x = x;
	m->y = y;
	lrg_spring_init_full(&m->open, 0.0f, 0.18f, 1.0f);
	lrg_spring_set_target(&m->open, 1.0f);
	self->menu_view->data = m;
	lrg_widget_set_visible(LRG_WIDGET(self->menu_view), TRUE);
	lattice_lrg_shell_relayout(self);
}

/* RET on the cursor's message: the menu at its row. */
static void
open_menu_at_cursor(
	LatticeLrgBackend   *self,
	LatticeTimelineItem *item
){
	gint position = lattice_timeline_cursor_find(G_LIST_MODEL(self->pane->timeline), self->pane->cursor_id);
	LrgWidget *row = position >= 0 ? lrg_flow_list_get_row(self->pane->timeline_list, (guint)position) : NULL;
	LrgWidget *near = row != NULL ? row : LRG_WIDGET(self->pane->timeline_list);

	lattice_lrg_open_menu(self, item, lrg_widget_get_world_x(near) + 70.0f, lrg_widget_get_world_y(near) + 24.0f);
}

/* Keys while the menu is open: it takes them all. */
gboolean
lattice_lrg_menu_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	Menu *m;
	gint n;
	gint step = 0;
	gfloat x;
	gfloat y;
	gfloat h;
	guint shown;

	if (!lattice_lrg_menu_is_open(self))
		return FALSE;
	m = self->menu_view->data;
	n = (gint)m->actions->len;
	if (strcmp(key, "ESC") == 0 || strcmp(key, "C-g") == 0 || strcmp(key, "q") == 0)
	{
		lattice_lrg_close_menu(self);
		return TRUE;
	}
	if (strcmp(key, "RET") == 0 || strcmp(key, "SPC") == 0)
	{
		menu_choose(self, m->selected);
		return TRUE;
	}
	if (strcmp(key, "Down") == 0 || strcmp(key, "j") == 0 || strcmp(key, "C-n") == 0 || strcmp(key, "TAB") == 0)
		step = 1;
	else if (strcmp(key, "Up") == 0 || strcmp(key, "k") == 0 || strcmp(key, "C-p") == 0)
		step = -1;
	m->selected = (m->selected + step + n) % n;
	shown = menu_place(self, m, (gfloat)self->width, (gfloat)self->height, &x, &y, &h);
	m->first = CLAMP(m->first, (guint)MAX(0, m->selected - (gint)shown + 1), (guint)m->selected);
	/* the pointer resting on another entry must not take it back */
	self->menu_view->inside = FALSE;
	lattice_lrg_wake(self);
	return TRUE;
}

/* ── the commands ─────────────────────────────────────────────────────── */

static LatticeLrgBackend *
owner(
	LatticeCommands *commands
){
	return g_object_get_data(G_OBJECT(commands), "lattice-lrg-backend");
}

static void
cmd_select(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	gint64 n = argument != NULL && *argument != '\0' ? g_ascii_strtoll(argument, NULL, 10) : 1;

	lattice_lrg_cursor_move(owner(commands), (gint)CLAMP(n, 1, 9999) * GPOINTER_TO_INT(user_data));
}

static void
cmd_select_end(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	lattice_lrg_cursor_end(owner(commands), user_data != NULL);
}

static void
cmd_enter_thread(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	enter_thread(owner(commands));
}

static void
cmd_leave_thread(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	(void)lattice_lrg_leave_thread(owner(commands));
}

/* One key on the selected message. */
static void
cmd_on_message(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	const gchar *action = user_data;
	LatticeTimelineItem *item = lattice_lrg_cursor_item(self);

	(void)argument;
	if (item != NULL && strcmp(action, "menu") == 0)
		open_menu_at_cursor(self, item);
	else if (item != NULL)
		lattice_lrg_message_action(self, item, action);
	else if (strcmp(action, "reply") == 0)
		(void)lattice_commands_run(commands, "reply-last");
	else if (strcmp(action, "edit") == 0)
		(void)lattice_commands_run(commands, "edit-last");
	else
		lattice_minibuffer_message(self->minibuffer, "Select a message first (j / k)");
}

/* reply-last and edit-last of the conversation that is open: the library's
 * own know the room, and a thread has a composer of its own. */
static void
cmd_reply_last(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	LatticeLrgPane *pane = self->pane;
	guint n;

	(void)argument;
	(void)user_data;
	for (n = pane->controller != NULL && pane->timeline != NULL ? g_list_model_get_n_items(G_LIST_MODEL(pane->timeline)) : 0; n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(pane->timeline), n - 1);

		if (lattice_timeline_item_get_is_own(item) || !lattice_chat_controller_can_reply(pane->controller, item))
			continue;
		if (lattice_chat_controller_get_editing(pane->controller) != NULL)
			lattice_lrg_composer_leave_mode(pane);
		lattice_chat_controller_set_reply_to(pane->controller, lattice_timeline_item_get_event_id(item));
		lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(pane->entry));
		lattice_lrg_composer_mode_changed(pane);
		return;
	}
	lattice_minibuffer_message(self->minibuffer, pane->controller != NULL ? "Nothing to reply to" : "Open a room first");
}

static void
cmd_edit_last(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = owner(commands);
	g_autofree gchar *text = NULL;

	(void)argument;
	(void)user_data;
	if (self->pane->controller == NULL || !lattice_chat_controller_start_edit_last(self->pane->controller, &text))
	{
		lattice_minibuffer_message(self->minibuffer, "No message of yours to edit");
		return;
	}
	lattice_lrg_composer_begin_edit(self->pane, text != NULL ? text : "");
}

void
lattice_lrg_actions_register(
	LatticeLrgBackend *self
){
	static const struct { const gchar *name; const gchar *what; const gchar *action; } on_message[] = {
		{ "message-reply", "Reply to the selected message (else the newest)", "reply" },
		{ "message-thread", "Reply in the selected message's thread", "thread" },
		{ "message-edit", "Edit the selected message (yours; else your newest)", "edit" },
		{ "message-react", "React to the selected message", "react" },
		{ "message-pin", "Pin or unpin the selected message", "toggle-pin" },
		{ "message-forward", "Forward the selected message", "forward" },
		{ "message-share", "Share the selected message (link, QR code)", "share" },
		{ "message-copy", "Copy the selected message as Markdown", "copy-markdown" },
		{ "message-copy-plain", "Copy the selected message as plain text", "copy-plain" },
		{ "message-copy-org", "Copy the selected message as org", "copy-org" },
		{ "message-copy-link", "Copy a link to the selected message", "copy-link" },
		{ "message-source", "The selected message's source", "source" },
		{ "message-remove", "Remove the selected message (with a reason)", "remove" },
		{ "message-menu", "Every action on the selected message", "menu" }
	};
	LatticeCommands *c = self->commands;
	guint i;

	lattice_commands_register(c, "select-next", "Select the next message", cmd_select, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "select-previous", "Select the previous message", cmd_select, GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "select-first", "Select the oldest message loaded", cmd_select_end, NULL, NULL);
	lattice_commands_register(c, "select-last", "Select the newest message", cmd_select_end, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "reply-last", "Reply to the newest message from someone else", cmd_reply_last, NULL, NULL);
	lattice_commands_register(c, "edit-last", "Edit your newest message", cmd_edit_last, NULL, NULL);
	lattice_commands_register(c, "thread-enter", "Open the selected message's thread", cmd_enter_thread, NULL, NULL);
	lattice_commands_register(c, "thread-leave", "Back from the thread to the room", cmd_leave_thread, NULL, NULL);
	for (i = 0; i < G_N_ELEMENTS(on_message); i++)
		lattice_commands_register(c, on_message[i].name, on_message[i].what, cmd_on_message,
		                          (gpointer)on_message[i].action, NULL);
}
