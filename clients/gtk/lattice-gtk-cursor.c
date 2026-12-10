/* lattice-gtk-cursor.c - the message cursor of the normal state (doom, vim)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Out of the composer (Escape), doom and vim move through messages the
 * way vim moves through lines:
 *
 *   j / k        the next / previous message (5k: five up)
 *   g g / G      the oldest loaded / the newest (and the bottom)
 *   l            into the selected message's thread (the threads pane;
 *                j / k then move through the thread)
 *   h            out of the thread, back to its first message in the room
 *   Escape       no message selected
 *
 * and act on the selected one (lattice-gtk-keys.c binds the keys:
 * r reply, t reply in thread, e edit, + react, p pin, f forward, s share,
 * y copy as Markdown, Y copy the link, v source, d d remove, RET the
 * menu).  Every action is the one the message menu runs
 * (lattice_gtk_message_action()).
 *
 * The selection is a message (its event id, or its transaction id while
 * it is being sent), not a row: rows are recycled, and a bound row gets
 * the "lattice-row-cursor" class when it shows the selected message
 * (lattice_gtk_cursor_bind()).  Day dividers, the unread marker, state
 * changes (joins, topics) and security notices are skipped.  The message
 * toolbar shows over the selection, as it does under the pointer.
 *
 * Each pane (a tile, the thread) has its own selection; the keys act on
 * the thread while it has them (after l), else on the focused tile.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* the message's key: its event id, or the transaction id of a local echo */
static const gchar *
item_key(
	LatticeTimelineItem *item
){
	return lattice_timeline_item_get_event_id(item) != NULL ? lattice_timeline_item_get_event_id(item)
	                                                        : lattice_timeline_item_get_txn_id(item);
}

/* whether the cursor stops on @item */
static gboolean
selectable(
	LatticeTimelineItem *item
){
	if (lattice_timeline_item_is_virtual(item) || item_key(item) == NULL)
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

/*
 * lattice_gtk_cursor_pane:
 *
 * The pane the normal state's keys act on: the thread (after l, while
 * the threads pane shows it), else the focused tile.
 */
LatticeGtkChat *
lattice_gtk_cursor_pane(
	LatticeGtkBackend *self
){
	LatticeGtkChat *thread = lattice_gtk_threads_get_chat(self);

	if (self->cursor_in_thread && thread != NULL && thread->timeline != NULL)
		return thread;
	self->cursor_in_thread = FALSE;
	return self->chat;
}

/* the position of the selected message in @chat, or -1 */
static gint
cursor_position(
	LatticeGtkChat *chat
){
	GListModel *list = chat->timeline != NULL ? G_LIST_MODEL(chat->timeline) : NULL;
	guint n;
	guint i;

	if (list == NULL || chat->cursor_id == NULL)
		return -1;
	n = g_list_model_get_n_items(list);
	/* the newest first: the selection is usually near the bottom */
	for (i = n; i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, i - 1);

		if (g_strcmp0(item_key(item), chat->cursor_id) == 0 ||
		    g_strcmp0(lattice_timeline_item_get_txn_id(item), chat->cursor_id) == 0)
			return (gint)(i - 1);
	}
	return -1;
}

/* the rows on screen (bound, with a message) */
static void
collect_rows(
	GtkWidget *widget,
	GPtrArray *out
){
	GtkWidget *child;

	if (g_object_get_data(G_OBJECT(widget), "lattice-item") != NULL)
	{
		g_ptr_array_add(out, widget);
		return;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
		collect_rows(child, out);
}

/*
 * lattice_gtk_cursor_row:
 *
 * Returns: (transfer none) (nullable): the bound row showing @chat's
 *   selected message
 */
GtkWidget *
lattice_gtk_cursor_row(
	LatticeGtkChat *chat
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	guint i;

	if (chat->cursor_id == NULL || chat->widgets_gone)
		return NULL;
	collect_rows(GTK_WIDGET(chat->view), rows);
	for (i = 0; i < rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");

		if (g_strcmp0(item_key(item), chat->cursor_id) == 0)
			return row;
	}
	return NULL;
}

/* where @item is in @chat's transcript (the newest end searched first) */
static gboolean
position_of(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	guint               *position
){
	GListModel *list = G_LIST_MODEL(chat->timeline);
	guint i;

	for (i = g_list_model_get_n_items(list); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) at = g_list_model_get_item(list, i - 1);

		if (at == item)
		{
			*position = i - 1;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * start_position:
 *
 * Where the first j or k starts: the lowest message whose row is on
 * screen (the one you are reading), else the newest.
 */
static gint
start_position(
	LatticeGtkChat *chat
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	gint best = -1;
	gfloat best_y = -1.0f;
	gfloat height = (gfloat)gtk_widget_get_height(chat->scroller);
	guint i;

	collect_rows(GTK_WIDGET(chat->view), rows);
	for (i = 0; i < rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");
		graphene_rect_t r;
		guint position;

		if (!selectable(item) || !gtk_widget_get_mapped(row) ||
		    !gtk_widget_compute_bounds(row, chat->scroller, &r) ||
		    r.origin.y < 0.0f || r.origin.y + r.size.height > height + 1.0f ||
		    !position_of(chat, item, &position))
			continue;
		if (r.origin.y > best_y)
		{
			best_y = r.origin.y;
			best = (gint)position;
		}
	}
	if (best >= 0)
		return best;
	return (gint)g_list_model_get_n_items(G_LIST_MODEL(chat->timeline)) - 1;
}

/* the toolbar over the selection, once its row is on screen */
static gboolean
show_toolbar(
	gpointer user_data
){
	LatticeGtkChat *chat = user_data;
	GtkWidget *row;

	chat->cursor_toolbar_id = 0;
	row = lattice_gtk_cursor_row(chat);
	if (row != NULL && gtk_widget_get_mapped(row))
		lattice_gtk_chat_hover_row(chat, row);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_cursor_refresh:
 *
 * The rows on screen marked (or not) as the selection, the toolbar over
 * it.
 */
void
lattice_gtk_cursor_refresh(
	LatticeGtkChat *chat
){
	g_autoptr(GPtrArray) rows = g_ptr_array_new();
	guint i;

	if (chat->widgets_gone)
		return;
	collect_rows(GTK_WIDGET(chat->view), rows);
	for (i = 0; i < rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(rows, i);
		LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");

		if (chat->cursor_id != NULL && g_strcmp0(item_key(item), chat->cursor_id) == 0)
			gtk_widget_add_css_class(row, "lattice-row-cursor");
		else
			gtk_widget_remove_css_class(row, "lattice-row-cursor");
	}
	if (chat->cursor_id == NULL)
		return;
	/* after the scroll is laid out: the row may only now be bound */
	if (chat->cursor_toolbar_id == 0)
		chat->cursor_toolbar_id = g_timeout_add(60, show_toolbar, chat);
}

/*
 * lattice_gtk_cursor_bind:
 *
 * A row bound to @item: marked when it is the selection.
 */
void
lattice_gtk_cursor_bind(
	LatticeGtkChat      *chat,
	GtkWidget           *row,
	LatticeTimelineItem *item
){
	if (chat->cursor_id != NULL && item != NULL && g_strcmp0(item_key(item), chat->cursor_id) == 0)
		gtk_widget_add_css_class(row, "lattice-row-cursor");
	else
		gtk_widget_remove_css_class(row, "lattice-row-cursor");
}

/* @position selected and brought on screen */
static void
select_position(
	LatticeGtkChat *chat,
	guint           position
){
	GListModel *list = G_LIST_MODEL(chat->timeline);
	g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, position);
	guint i;
	gboolean last = TRUE;

	if (item == NULL)
		return;
	g_free(chat->cursor_id);
	chat->cursor_id = g_strdup(item_key(item));
	for (i = position + 1; last && i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeTimelineItem) after = g_list_model_get_item(list, i);

		last = !selectable(after);
	}
	/* the newest: the bottom, where new messages are followed again */
	if (last)
		lattice_gtk_chat_scroll_to_bottom(chat);
	else
		gtk_list_view_scroll_to(chat->view, position, GTK_LIST_SCROLL_NONE, NULL);
	lattice_gtk_cursor_refresh(chat);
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

			if (selectable(item))
				return at;
		}
	}
	return -1;
}

/*
 * lattice_gtk_cursor_move:
 *
 * The selection @count messages down (positive) or up (negative).  With
 * nothing selected, the first step selects the message you are reading
 * (the lowest on screen).  Stops at the ends.
 *
 * Returns: whether a message is selected
 */
gboolean
lattice_gtk_cursor_move(
	LatticeGtkBackend *self,
	gint               count
){
	LatticeGtkChat *chat = lattice_gtk_cursor_pane(self);
	GListModel *list;
	gint position;
	gint n;
	gint step;
	gint left;

	if (chat == NULL || chat->timeline == NULL)
		return FALSE;
	list = G_LIST_MODEL(chat->timeline);
	n = (gint)g_list_model_get_n_items(list);
	if (n == 0)
		return FALSE;
	position = cursor_position(chat);
	left = ABS(count);
	if (position < 0)
	{
		/* the first step selects the message being read */
		position = nearest(list, n, CLAMP(start_position(chat), 0, n - 1), count >= 0 ? 1 : -1);
		if (position < 0)
			return FALSE;
		left = MAX(left - 1, 0);
	}
	step = count >= 0 ? 1 : -1;
	while (left > 0)
	{
		gint at = position + step;

		while (at >= 0 && at < n)
		{
			g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)at);

			if (selectable(item))
				break;
			at += step;
		}
		if (at < 0 || at >= n)
			break;
		position = at;
		left--;
	}
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, (guint)position);

		if (!selectable(item))
			return FALSE;
	}
	select_position(chat, (guint)position);
	return TRUE;
}

/*
 * lattice_gtk_cursor_ends:
 *
 * g g (@newest FALSE): the oldest message loaded; G: the newest, at the
 * bottom.
 */
void
lattice_gtk_cursor_ends(
	LatticeGtkBackend *self,
	gboolean           newest
){
	LatticeGtkChat *chat = lattice_gtk_cursor_pane(self);
	GListModel *list;
	guint n;
	guint i;

	if (chat == NULL || chat->timeline == NULL)
		return;
	list = G_LIST_MODEL(chat->timeline);
	n = g_list_model_get_n_items(list);
	for (i = 0; i < n; i++)
	{
		guint at = newest ? n - 1 - i : i;
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, at);

		if (selectable(item))
		{
			select_position(chat, at);
			if (newest)
				lattice_gtk_chat_scroll_to_bottom(chat);
			return;
		}
	}
	if (newest)
		lattice_gtk_chat_scroll_to_bottom(chat);
}

/*
 * lattice_gtk_cursor_clear:
 *
 * Nothing selected (Escape in the normal state), in @chat.
 */
void
lattice_gtk_cursor_clear(
	LatticeGtkChat *chat
){
	if (chat == NULL)
		return;
	g_clear_handle_id(&chat->cursor_toolbar_id, g_source_remove);
	if (chat->cursor_id == NULL)
		return;
	g_clear_pointer(&chat->cursor_id, g_free);
	lattice_gtk_cursor_refresh(chat);
	lattice_gtk_message_toolbar_clear(chat);
}

/*
 * lattice_gtk_cursor_item:
 *
 * Returns: (transfer none) (nullable): the selected message of the pane
 *   the keys act on
 */
LatticeTimelineItem *
lattice_gtk_cursor_item(
	LatticeGtkBackend *self
){
	LatticeGtkChat *chat = lattice_gtk_cursor_pane(self);
	gint position;
	LatticeTimelineItem *item;

	if (chat == NULL || (position = cursor_position(chat)) < 0)
		return NULL;
	item = g_list_model_get_item(G_LIST_MODEL(chat->timeline), (guint)position);
	g_object_unref(item);   /* the model keeps it */
	return item;
}

/*
 * lattice_gtk_cursor_enter_thread:
 *
 * l: the selected message's thread (its root's, for a reply in one) in
 * the threads pane, the keys there, its first message selected.
 */
void
lattice_gtk_cursor_enter_thread(
	LatticeGtkBackend *self
){
	LatticeGtkChat *chat = lattice_gtk_cursor_pane(self);
	LatticeTimelineItem *item = lattice_gtk_cursor_item(self);
	LatticeGtkChat *thread;
	const gchar *root;

	if (item == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "Select a message first (j / k)");
		return;
	}
	if (chat->thread_root != NULL)
		return;
	root = lattice_timeline_item_get_thread_root(item);
	if (root == NULL && lattice_timeline_item_get_thread(item) == NULL)
	{
		lattice_minibuffer_message(self->minibuffer, "No thread on this message (t replies in a thread)");
		return;
	}
	if (root == NULL)
		root = lattice_timeline_item_get_event_id(item);
	lattice_gtk_threads_open(self, chat->room_id, root);
	thread = lattice_gtk_threads_get_chat(self);
	if (thread == NULL)
		return;
	/* the keys stay in the normal state, in the thread */
	gtk_widget_grab_focus(GTK_WIDGET(thread->view));
	self->cursor_in_thread = TRUE;
	g_free(thread->cursor_id);
	thread->cursor_id = NULL;
	lattice_gtk_cursor_ends(self, FALSE);
	lattice_minibuffer_message(self->minibuffer, "-- THREAD -- (h: back to the room)");
}

/*
 * lattice_gtk_cursor_leave_thread:
 *
 * h: out of the thread: the pane closes, the room has the keys again,
 * the thread's first message selected there.
 */
void
lattice_gtk_cursor_leave_thread(
	LatticeGtkBackend *self
){
	LatticeGtkChat *thread = lattice_gtk_threads_get_chat(self);
	g_autofree gchar *root = NULL;
	guint position;

	if (!self->cursor_in_thread || thread == NULL)
		return;
	root = g_strdup(thread->thread_root);
	lattice_gtk_cursor_clear(thread);
	self->cursor_in_thread = FALSE;
	lattice_gtk_threads_close(self);
	if (self->chat == NULL || self->chat->timeline == NULL)
		return;
	gtk_widget_grab_focus(GTK_WIDGET(self->chat->view));
	if (root != NULL && lattice_timeline_model_lookup(self->chat->timeline, root, &position) != NULL)
		select_position(self->chat, position);
	lattice_minibuffer_message(self->minibuffer, "-- NORMAL --");
}

/* ── smooth scrolling (C-e / C-y) ────────────────────────────────────── */

/* how fast the view closes on where it is going (1/s): ~90 % in 130 ms */
#define SMOOTH_RATE (18.0)

static gboolean
on_smooth_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;
	GtkAdjustment *adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(widget));
	gint64 now = gdk_frame_clock_get_frame_time(clock);
	gdouble dt = chat->smooth_last > 0 ? (gdouble)(now - chat->smooth_last) / G_USEC_PER_SEC : 1.0 / 60.0;
	gdouble value = gtk_adjustment_get_value(adj);
	gdouble top = gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj);
	gdouble next;

	chat->smooth_last = now;
	/* the user scrolled meanwhile (the wheel, a drag): theirs wins */
	if (ABS(value - chat->smooth_set) > 2.0)
		goto done;
	chat->smooth_target = CLAMP(chat->smooth_target, gtk_adjustment_get_lower(adj), MAX(top, 0.0));
	next = value + (chat->smooth_target - value) * (1.0 - exp(-SMOOTH_RATE * CLAMP(dt, 0.0, 0.1)));
	if (ABS(chat->smooth_target - next) < 0.5)
		next = chat->smooth_target;
	gtk_adjustment_set_value(adj, next);
	chat->smooth_set = gtk_adjustment_get_value(adj);
	if (next != chat->smooth_target && chat->smooth_set == next)
		return G_SOURCE_CONTINUE;
done:
	chat->smooth_tick_id = 0;
	chat->smooth_last = 0;
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_chat_smooth_scroll:
 *
 * The transcript glides @pixels down (negative: up), easing out; another
 * call while it glides adds to where it is going (a held key keeps it
 * moving).  Without animations (gtk-enable-animations off) it jumps.
 */
void
lattice_gtk_chat_smooth_scroll(
	LatticeGtkChat *chat,
	gdouble         pixels
){
	GtkAdjustment *adj;
	gboolean animate = TRUE;

	if (chat == NULL || chat->widgets_gone)
		return;
	adj = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(chat->scroller));
	g_object_get(gtk_widget_get_settings(chat->scroller), "gtk-enable-animations", &animate, NULL);
	if (!animate)
	{
		gtk_adjustment_set_value(adj, gtk_adjustment_get_value(adj) + pixels);
		return;
	}
	if (chat->smooth_tick_id == 0)
	{
		chat->smooth_target = gtk_adjustment_get_value(adj);
		chat->smooth_set = chat->smooth_target;
		chat->smooth_last = 0;
		chat->smooth_tick_id = gtk_widget_add_tick_callback(chat->scroller, on_smooth_tick, chat, NULL);
	}
	chat->smooth_target += pixels;
}

/*
 * lattice_gtk_chat_smooth_stop:
 *
 * No glide (the room changes, the pane goes).
 */
void
lattice_gtk_chat_smooth_stop(
	LatticeGtkChat *chat
){
	if (chat->smooth_tick_id != 0 && !chat->widgets_gone)
		gtk_widget_remove_tick_callback(chat->scroller, chat->smooth_tick_id);
	chat->smooth_tick_id = 0;
	chat->smooth_last = 0;
}
