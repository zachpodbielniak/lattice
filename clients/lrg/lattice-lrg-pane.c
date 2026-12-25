/* lattice-lrg-pane.c - the conversations beside each other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pane is one conversation with all that belongs to it (LatticeLrgPane).
 * self->pane is the one with the focus: commands, keys, the room list and
 * the daemon are about that one.  A pane's own views (its header, banner,
 * transcript, composer) are about their pane, whichever has the focus.
 */

#include "lattice-lrg-private.h"

/* What a pane holds besides its widgets, which are the canvas's. */
void
lattice_lrg_pane_clear(
	LatticeLrgPane *pane
){
	pane->call_view = pane->call_strip = NULL;
	pane->header = pane->chat = pane->home = pane->banner = pane->bar = pane->popup = NULL;
	pane->timeline_list = NULL;
	pane->entry = NULL;
	g_clear_object(&pane->completion);
	g_clear_object(&pane->matches);
	g_clear_pointer(&pane->seen_reactions, g_hash_table_unref);
	lattice_lrg_timeline_forget_members(pane);
	g_clear_pointer(&pane->reveal_id, g_free);
	if (pane->older_cancel != NULL)
		(void)g_cancellable_cancel(pane->older_cancel);
	g_clear_object(&pane->older_cancel);
}

static void
pane_free(
	gpointer data
){
	LatticeLrgPane *pane = data;

	lattice_lrg_pane_clear(pane);
	g_free(pane);
}

/* The panes of a backend; there is one from the start to the end. */
void
lattice_lrg_panes_init(
	LatticeLrgBackend *self
){
	self->panes = g_ptr_array_new_with_free_func(pane_free);
	self->pane = g_new0(LatticeLrgPane, 1);
	self->pane->self = self;
	g_ptr_array_add(self->panes, self->pane);
}

void
lattice_lrg_panes_finalize(
	LatticeLrgBackend *self
){
	self->pane = NULL;
	g_clear_pointer(&self->panes, g_ptr_array_unref);
}

/* ── which one ────────────────────────────────────────────────────────── */

/* The pane whose conversation @controller is, or NULL: it is not open any more. */
LatticeLrgPane *
lattice_lrg_pane_with(
	LatticeLrgBackend     *self,
	LatticeChatController *controller
){
	guint i;

	for (i = 0; controller != NULL && self->panes != NULL && i < self->panes->len; i++)
	{
		LatticeLrgPane *pane = g_ptr_array_index(self->panes, i);

		if (pane->controller == controller)
			return pane;
	}
	return NULL;
}

/* The pane that shows this room, or this thread of it, or NULL. */
LatticeLrgPane *
lattice_lrg_pane_showing(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *thread_root
){
	guint i;

	for (i = 0; room_id != NULL && i < self->panes->len; i++)
	{
		LatticeLrgPane *pane = g_ptr_array_index(self->panes, i);

		if (g_strcmp0(pane->room_id, room_id) == 0 && g_strcmp0(pane->thread_root, thread_root) == 0)
			return pane;
	}
	return NULL;
}

void
lattice_lrg_panes_foreach(
	LatticeLrgBackend *self,
	void             (*func)(LatticeLrgPane *pane)
){
	guint i;

	for (i = 0; i < self->panes->len; i++)
		func(g_ptr_array_index(self->panes, i));
}

/*
 * lattice_lrg_tell_shown:
 *
 * Tells the account which room is looked at: what arrives there does not
 * notify, and what is there counts as read.  That is one room, itself and
 * not a thread of it, and only when somebody looks: under the lock, or while
 * another window has the focus, it is told later (room_untold).
 */
void
lattice_lrg_tell_shown(
	LatticeLrgBackend *self
){
	const gchar *room = self->pane->thread_root == NULL ? self->pane->room_id : NULL;

	self->room_untold = room != NULL && (lattice_lrg_is_locked(self) || !self->focused);
	if (!lattice_lrg_is_locked(self))
		lattice_app_open_room(self->app, self->room_untold ? NULL : room);
}

/*
 * lattice_lrg_pane_focus:
 *
 * The keys, the commands, the room list and the daemon are about @pane from
 * now on.  A menu, a picker or a picture belonged to the other one.
 */
void
lattice_lrg_pane_focus(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LatticeLrgPane *old = self->pane;

	if (old == pane)
		return;
	if (old->room_id != NULL)
		lattice_app_set_typing(self->app, old->room_id, FALSE);
	lattice_lrg_close_menu(self);
	lattice_lrg_close_picker(self);
	lattice_lrg_close_viewer(self);
	lattice_lrg_close_theatre(self);
	self->pane = pane;
	if (self->commands != NULL)
		lattice_commands_set_room_id(self->commands, pane->room_id);
	lattice_lrg_tell_shown(self);
	if (pane->room_id != NULL)
		lattice_lrg_sidebar_reveal(self);
	if (!lattice_lrg_is_covered(self) && !lattice_lrg_is_locked(self))
		lrg_canvas_set_focused_widget(self->canvas, pane->controller != NULL && !lattice_keymap_is_modal(self->keymap)
		                              ? LRG_WIDGET(pane->entry) : NULL);
	lattice_lrg_timeline_seen(pane);
	lattice_lrg_shell_relayout(self);
}

/* A click into another pane's entry gives it the keyboard before anybody else hears of it. */
void
lattice_lrg_panes_follow(
	LatticeLrgBackend *self
){
	LrgWidget *focus = lrg_canvas_get_focused_widget(self->canvas);
	guint i;

	if (focus == NULL || focus == LRG_WIDGET(self->pane->entry))
		return;
	for (i = 0; i < self->panes->len; i++)
	{
		LatticeLrgPane *pane = g_ptr_array_index(self->panes, i);

		if (focus == LRG_WIDGET(pane->entry))
		{
			lattice_lrg_pane_focus(pane);
			lrg_canvas_set_focused_widget(self->canvas, focus);
			return;
		}
	}
}

/* The focus @step panes on, around the end. */
void
lattice_lrg_panes_step(
	LatticeLrgBackend *self,
	gint               step
){
	guint at = 0;

	if (self->panes->len < 2 || !g_ptr_array_find(self->panes, self->pane, &at))
	{
		lattice_lrg_set_status(self, "There is only one pane");
		return;
	}
	lattice_lrg_pane_focus(g_ptr_array_index(self->panes, (at + self->panes->len + (guint)step) % self->panes->len));
}

/* ── one more, one less ───────────────────────────────────────────────── */

/* How the space is shared now; another arrangement starts anew. */
LatticeLrgTileShares *
lattice_lrg_pane_shares(
	LatticeLrgBackend *self,
	const gchar       *layout
){
	if (self->shares_n != self->panes->len || g_strcmp0(self->shares_layout, layout) != 0)
	{
		lattice_lrg_tile_shares_init(&self->shares, layout);
		g_free(self->shares_layout);
		self->shares_layout = g_strdup(layout);
		self->shares_n = self->panes->len;
		if (self->dragging == LATTICE_LRG_DRAG_DIVIDER)
			self->dragging = LATTICE_LRG_DRAG_NOTHING;
	}
	return &self->shares;
}

/* Whether @n panes would each be large enough to use. */
static gboolean
fits(
	LatticeLrgBackend *self,
	guint              n,
	const gchar       *wanted
){
	g_autofree gchar *layout = wanted != NULL ? g_strdup(wanted) : lattice_config_get_string(self->config, "ui.tile_layout");
	/* the room's panel makes way */
	gfloat width = lrg_widget_get_width(LRG_WIDGET(self->tiles)) +
	               (lattice_lrg_info_is_shown(self) ? lrg_widget_get_width(LRG_WIDGET(self->info_view)) + self->look_gap : 0.0f);
	gfloat height = lrg_widget_get_height(LRG_WIDGET(self->tiles));
	guint i;

	for (i = 0; i < n; i++)
	{
		LatticeLrgTile t = lattice_lrg_tiles_place(layout, NULL, n, i, width, height, self->look_gap);

		if (t.width < LATTICE_LRG_PANE_MIN_WIDTH || t.height < LATTICE_LRG_PANE_MIN_HEIGHT)
			return FALSE;
	}
	return TRUE;
}

/*
 * lattice_lrg_open_beside:
 *
 * Opens @room_id in a pane of its own after the focused one.  A room that is
 * open already gets the focus instead: it has one draft and one place.
 * @layout is how the panes are arranged from then on, NULL as they are.
 */
void
lattice_lrg_open_beside(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *layout
){
	g_autofree gchar *room = g_strdup(room_id);
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, room);
	LatticeLrgPane *pane;
	guint at = 0;

	/* nothing beside nothing, and an invitation is not a room yet */
	if (self->pane->room_id == NULL || item == NULL || lattice_lrg_pane_showing(self, room, NULL) != NULL ||
	    (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		lattice_lrg_open_room(self, room);
		return;
	}
	if (self->panes->len >= LATTICE_LRG_MAX_PANES || !fits(self, self->panes->len + 1, layout))
	{
		lattice_lrg_set_status(self, "There is no space for another pane: make the window larger or close one");
		return;
	}
	/* arranged another way only when there is one more to arrange */
	if (layout != NULL)
		lattice_lrg_set_layout(self, layout);
	pane = g_new0(LatticeLrgPane, 1);
	pane->self = self;
	(void)g_ptr_array_find(self->panes, self->pane, &at);
	g_ptr_array_insert(self->panes, (gint)at + 1, pane);
	pane->seen_reactions = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	lattice_lrg_shell_build_pane(pane);
	lattice_lrg_pane_focus(pane);
	lattice_lrg_open_room(self, room);
}

/* Closes @pane; the last one only closes its room. */
void
lattice_lrg_pane_close(
	LatticeLrgPane *pane
){
	LatticeLrgBackend *self = pane->self;
	LrgWidget *chat = LRG_WIDGET(pane->chat);
	guint at = 0;

	if (self->panes->len < 2)
	{
		lattice_lrg_open_room(self, NULL);
		return;
	}
	(void)g_ptr_array_find(self->panes, pane, &at);
	if (self->pane == pane)
		lattice_lrg_pane_focus(g_ptr_array_index(self->panes, at > 0 ? at - 1 : 1));
	lattice_lrg_pane_leave(pane);
	lattice_lrg_banner_room_changed(pane);
	lattice_lrg_call_room_changed(pane);
	/* its widgets may live a moment longer than it does */
	g_signal_handlers_disconnect_by_data(pane->timeline_list, pane);
	g_signal_handlers_disconnect_by_data(pane->entry, pane);
	lrg_flow_list_set_model(pane->timeline_list, NULL);
	if (lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(pane->entry))
		lrg_canvas_set_focused_widget(self->canvas, NULL);
	/* off the list first: taking the widget out lays the others out at once */
	(void)g_ptr_array_steal_index(self->panes, at);
	lrg_container_remove_child(LRG_CONTAINER(self->tiles), chat);
	pane_free(pane);
	lattice_lrg_shell_relayout(self);
}

void
lattice_lrg_panes_close_others(
	LatticeLrgBackend *self
){
	guint i;

	for (i = self->panes->len; i > 0; i--)
		if (g_ptr_array_index(self->panes, i - 1) != self->pane)
			lattice_lrg_pane_close(g_ptr_array_index(self->panes, i - 1));
}

typedef struct
{
	LatticeLrgBackend *self;
	LatticeLrgPane    *pane;    /* only compared: it may be gone */
} CloseLater;

static gboolean
on_close_later(
	gpointer user_data
){
	CloseLater *c = user_data;

	if (c->self->app != NULL && c->self->panes->len > 1 && g_ptr_array_find(c->self->panes, c->pane, NULL))
		lattice_lrg_pane_close(c->pane);
	g_object_unref(c->self);
	g_free(c);
	return G_SOURCE_REMOVE;
}

/* For the pane's own button: the click is still being handled by what this removes. */
void
lattice_lrg_pane_close_later(
	LatticeLrgPane *pane
){
	CloseLater *c = g_new0(CloseLater, 1);

	c->self = g_object_ref(pane->self);
	c->pane = pane;
	g_idle_add(on_close_later, c);
}
