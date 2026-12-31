/* lattice-lrg-sidebar.c - the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A filter over a flow list of the rows lattice-lrg-sidebar-model.c lays
 * out.  Folding, order and counts are the library's.
 */

#include "lattice-lrg-private.h"

#include <math.h>

#define ROW_HEIGHT     (58.0f)
#define HEADING_HEIGHT (34.0f)
#define FILTER_HEIGHT  (38.0f)

/* What a row keeps between frames. */
typedef struct
{
	LatticeLrgSidebarEntry *entry;
	LrgSpring               selected;
	LrgSpring               hover;
	gboolean                stepped;
} Row;

static void
row_free(
	gpointer data
){
	Row *row = data;

	g_clear_object(&row->entry);
	g_free(row);
}

static gfloat
row_measure(
	LatticeLrgView *view,
	gfloat          width
){
	Row *row = view->data;

	(void)width;
	return lattice_lrg_sidebar_entry_get_room(row->entry) != NULL ? ROW_HEIGHT : HEADING_HEIGHT;
}

static gboolean
row_step(
	LatticeLrgView *view,
	gfloat          delta
){
	Row *row = view->data;
	LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(row->entry);
	gboolean selected = room != NULL && view->lattice->pane->room_id != NULL &&
	                    g_strcmp0(lattice_room_list_item_get_room_id(room), view->lattice->pane->room_id) == 0;
	gboolean busy;

	lrg_spring_set_target(&row->selected, selected ? 1.0f : 0.0f);
	lrg_spring_set_target(&row->hover, view->inside ? 1.0f : 0.0f);
	if (!row->stepped || !view->lattice->effects.animations)
	{
		lrg_spring_snap(&row->selected, row->selected.target);
		lrg_spring_snap(&row->hover, row->hover.target);
		row->stepped = TRUE;
		return FALSE;
	}
	busy = lrg_spring_step(&row->selected, delta);
	return lrg_spring_step(&row->hover, delta) || busy;
}

/* ── what a row says about its room ───────────────────────────────────── */

/* Small marks before the time: encrypted, a direct chat, a call.  How wide they are. */
static gfloat
paint_marks(
	LatticeLrgView   *view,
	LrgPaintList     *list,
	LatticeRoomFlags  flags,
	gfloat            right,
	gfloat            y
){
	LatticeLrgBackend *self = view->lattice;
	GrlColor dim = lattice_lrg_color(self->palette.dim, 0.9);
	gfloat at = right;

	if ((flags & LATTICE_ROOM_FLAGS_CALL) != 0)
	{
		GrlColor lit = lattice_lrg_color(self->palette.success, 1.0);

		at -= 17.0f;
		lattice_lrg_paint_glyph(list, LATTICE_LRG_GLYPH_PHONE, at + 7.0f, y + 7.0f, 0.8f, &lit);
		lattice_lrg_view_tip_at(view, at, y, 15.0f, 15.0f, "A call is going on");
	}
	if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
	{
		LatticeTrustLevel trust = lattice_room_flags_get_trust(flags);
		GrlColor good = lattice_lrg_color(self->palette.success, 1.0);

		at -= 16.0f;
		lrg_paint_list_icon(list, LRG_ICON_LOCK, at + 1.0f, y + 1.0f, 12.0f, 1.5f,
		                    trust == LATTICE_TRUST_LEVEL_VERIFIED ? &good : &dim);
		lattice_lrg_view_tip_at(view, at, y, 15.0f, 15.0f, lattice_trust_level_describe(trust));
	}
	if ((flags & LATTICE_ROOM_FLAGS_DM) != 0)
	{
		at -= 16.0f;
		lrg_paint_list_icon(list, LRG_ICON_USER, at + 1.0f, y + 1.0f, 12.0f, 1.5f, &dim);
		lattice_lrg_view_tip_at(view, at, y, 15.0f, 15.0f, "A direct chat");
	}
	return right - at;
}

/* Online or away, on the corner of the other one's picture. */
static void
paint_presence(
	LatticeLrgView      *view,
	LrgPaintList        *list,
	LatticeRoomListItem *room,
	gfloat               x,
	gfloat               y
){
	const LatticeLrgPalette *p = &view->lattice->palette;
	LatticePresence presence = lattice_room_list_item_get_presence(room);
	GrlColor ring = lattice_lrg_color(p->panel, 1.0);
	GrlColor c = lattice_lrg_color(presence == LATTICE_PRESENCE_ONLINE ? p->success : p->warning, 1.0);
	g_autofree gchar *tip = NULL;

	if (presence != LATTICE_PRESENCE_ONLINE && presence != LATTICE_PRESENCE_UNAVAILABLE)
		return;
	tip = lattice_presence_describe(presence, lattice_room_list_item_get_status_message(room));
	lrg_paint_list_circle(list, x, y, 7.0f, &ring);
	lrg_paint_list_circle(list, x, y, 5.0f, &c);
	lattice_lrg_view_tip_at(view, x - 9.0f, y - 9.0f, 18.0f, 18.0f, tip);
}

/* A pill with a word in it; how wide it is. */
static gfloat
paint_pill(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	const gchar       *text,
	gfloat             right,
	gfloat             y,
	const GrlColor    *c
){
	gfloat w = lattice_lrg_label_width(self, text, 11.0f, LRG_FACE_BOLD) + 14.0f;

	lrg_paint_list_border(list, right - w, y, w, 18.0f, 9.0f, 1.0f, c);
	lattice_lrg_paint_label(self, list, text, right - w + 7.0f, y + 2.0f, 0.0f, 11.0f, LRG_FACE_BOLD, c);
	return w;
}

static void
heading_paint(
	LatticeLrgBackend      *self,
	LatticeLrgSidebarEntry *entry,
	LrgPaintList           *list,
	gfloat                  x,
	gfloat                  y,
	gfloat                  width
){
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	gboolean folded = lattice_lrg_sidebar_entry_get_folded(entry);
	guint highlights = 0;
	guint unread = lattice_lrg_sidebar_entry_get_unread(entry, &highlights);

	/* a dragged room would go here */
	if (self->dragging == LATTICE_LRG_DRAG_ROOM && g_strcmp0(self->drag_group, lattice_lrg_sidebar_entry_get_group(entry)) == 0)
		lattice_lrg_paint_selection(self, list, x + 6.0f, y + 3.0f, width - 12.0f, HEADING_HEIGHT - 6.0f, 1.0);
	lrg_paint_list_icon(list, folded ? LRG_ICON_CHEVRON_RIGHT : LRG_ICON_CHEVRON_DOWN, x + 10.0f, y + 13.0f, 12.0f, 1.8f,
	                    &dim);
	lattice_lrg_paint_label(self, list, lattice_lrg_sidebar_entry_get_label(entry), x + 28.0f, y + 10.0f, width - 84.0f,
	                        12.0f, LRG_FACE_BOLD, &dim);
	if (folded)
		lattice_lrg_paint_badge(self, list, unread, highlights > 0, x + width - 12.0f, y + 18.0f);
}

static void
row_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	const LatticeLrgPalette *p = &self->palette;
	Row *row = view->data;
	LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(row->entry);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor dim = lattice_lrg_color(p->dim, 1.0);
	guint unread;
	guint highlights;
	gfloat right = x + width - 14.0f;
	gfloat text;
	gfloat slide = 4.0f * CLAMP(row->hover.value, 0.0f, 1.0f);
	LatticeRoomFlags flags;
	const gchar *under;
	const gchar *mark;

	if (room == NULL)
	{
		heading_paint(self, row->entry, list, x, y, width);
		return;
	}
	flags = lattice_room_list_item_get_flags(room);
	mark = lattice_room_list_item_get_ai_mark(room);
	unread = lattice_room_list_item_get_unread_count(room);
	highlights = lattice_room_list_item_get_highlight_count(room);
	lattice_lrg_paint_selection(self, list, x + 6.0f, y + 2.0f, width - 12.0f, height - 4.0f,
	                            MAX(row->selected.value, row->hover.value * 0.45f));
	if (lattice_config_get_boolean(self->config, "ui.show_avatars"))
	{
		lattice_lrg_paint_avatar(self, list, lattice_room_list_item_get_room_id(room),
		                         lattice_room_list_item_get_name(room), lattice_room_list_item_get_avatar_mxc(room),
		                         x + 16.0f + slide, y + 10.0f, 38.0f);
		paint_presence(view, list, room, x + 50.0f + slide, y + 43.0f);
		text = x + 66.0f + slide;
	}
	else
	{
		text = x + 20.0f + slide;
		paint_presence(view, list, room, x + 11.0f, y + 20.0f);
	}

	/* right: when, and how much is unread */
	if (lattice_room_list_item_get_last_activity(room) > 0)
	{
		g_autofree gchar *format = lattice_config_get_string(self->config, "ui.time_format");
		g_autofree gchar *when = lattice_text_activity_label(lattice_room_list_item_get_last_activity(room),
		                                                     g_get_real_time() / 1000,
		                                                     lattice_time_format_from_string(format));
		gfloat w = lattice_lrg_label_width(self, when, 11.0f, LRG_FACE_REGULAR);

		lattice_lrg_paint_label(self, list, when, right - w, y + 12.0f, 0.0f, 11.0f, LRG_FACE_REGULAR, &dim);
		right -= w + 8.0f;
	}
	if ((flags & LATTICE_ROOM_FLAGS_IDENTITY_CHANGED) != 0)
	{
		GrlColor bad = lattice_lrg_color(p->error, 1.0);

		lrg_paint_list_icon(list, LRG_ICON_WARNING, right - 14.0f, y + 12.0f, 13.0f, 1.6f, &bad);
		right -= 20.0f;
	}
	right -= paint_marks(view, list, flags, right, y + 11.0f);
	lattice_lrg_paint_label(self, list, lattice_room_list_item_get_name(room), text, y + 10.0f, right - text, 14.0f,
	                        lattice_room_list_item_get_unread(room) ? LRG_FACE_BOLD : LRG_FACE_REGULAR, &fg);

	right = x + width - 14.0f;
	if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		GrlColor c = lattice_lrg_color(p->highlight, 1.0);

		right -= paint_pill(self, list, "Invite", right, y + 31.0f, &c) + 8.0f;
	}
	else if (unread > 0 || highlights > 0)
		right -= lattice_lrg_paint_badge(self, list, highlights > 0 ? highlights : unread, highlights > 0, right, y + 40.0f) + 8.0f;
	else if (lattice_room_list_item_get_unread(room))
	{
		/* unread, but nothing that notifies */
		GrlColor c = lattice_lrg_color(p->accent, 1.0);

		lrg_paint_list_circle(list, right - 5.0f, y + 40.0f, 5.0f, &c);
		right -= 18.0f;
	}
	/* a guess about the newest message, until it is read */
	if (mark != NULL && (strstr(mark, "spam") != NULL || strstr(mark, "reply") != NULL))
	{
		gboolean spam = strstr(mark, "spam") != NULL;
		GrlColor c = lattice_lrg_color(spam ? p->warning : p->highlight, 1.0);
		gfloat w = paint_pill(self, list, spam ? "spam?" : "reply?", right, y + 31.0f, &c);

		lattice_lrg_view_tip_at(view, right - w, y + 31.0f, w, 18.0f,
		                        spam ? "AI triage: the latest message looks like spam or a scam"
		                             : "AI triage: the latest message seems to need your reply");
		right -= w + 8.0f;
	}
	under = lattice_room_list_item_get_last_message(room);
	if (under == NULL || *under == '\0')
		under = lattice_room_list_item_get_topic(room);
	lattice_lrg_paint_label(self, list, under, text, y + 31.0f, right - text, 12.0f, LRG_FACE_REGULAR, &dim);
}

/* ── a room dragged to another group ──────────────────────────────────── */

/* How far a press has to go to be a drag */
#define DRAG_AFTER (8.0f)

void
lattice_lrg_drag_cancel(
	LatticeLrgBackend *self
){
	g_clear_pointer(&self->drag_room, g_free);
	g_clear_pointer(&self->drag_name, g_free);
	g_clear_pointer(&self->drag_group, g_free);
	g_clear_weak_pointer(&self->drag_row);
	self->dragging = LATTICE_LRG_DRAG_NOTHING;
}

/* The group under the pointer: a heading's, or that of the room there. */
static gchar *
group_under(
	LatticeLrgBackend *self,
	gfloat             x,
	gfloat             y
){
	LrgWidget *list = LRG_WIDGET(self->room_list);
	guint first;
	guint last;
	guint i;

	if (x < lrg_widget_get_world_x(list) || x >= lrg_widget_get_world_x(list) + lrg_widget_get_width(list) ||
	    y < lrg_widget_get_world_y(list) || y >= lrg_widget_get_world_y(list) + lrg_widget_get_height(list) ||
	    !lrg_flow_list_get_visible_range(self->room_list, &first, &last))
		return NULL;
	for (i = first; i <= last; i++)
	{
		LrgWidget *widget = lrg_flow_list_get_row(self->room_list, i);
		LatticeLrgSidebarEntry *entry;
		LatticeRoomListItem *room;
		const gchar *group;

		if (widget == NULL || y < lrg_widget_get_world_y(widget) || y >= lrg_widget_get_world_y(widget) + lrg_widget_get_height(widget))
			continue;
		entry = ((Row *)LATTICE_LRG_VIEW(widget)->data)->entry;
		room = lattice_lrg_sidebar_entry_get_room(entry);
		group = room != NULL ? lattice_room_list_model_get_group_id(self->rooms, lattice_room_list_item_get_room_id(room))
		                     : lattice_lrg_sidebar_entry_get_group(entry);
		/* invitations are answered, not sorted */
		return g_strcmp0(group, LATTICE_ROOM_GROUP_INVITES) == 0 ? NULL : g_strdup(group);
	}
	return NULL;
}

/* The pointer's part of it; TRUE when the row has nothing more to do with the event. */
static gboolean
drag_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Row *row = view->data;
	LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(row->entry);
	gfloat x = lrg_ui_event_get_x(event);
	gfloat y = lrg_ui_event_get_y(event);

	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		lattice_lrg_drag_cancel(self);
		if (lrg_ui_event_get_button(event) != 0 || room == NULL || lattice_room_list_item_get_smart_folder_id(room) != NULL ||
		    (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_INVITE) != 0)
			return FALSE;
		self->drag_room = g_strdup(lattice_room_list_item_get_room_id(room));
		self->drag_name = g_strdup(lattice_room_list_item_get_name(room));
		g_set_weak_pointer(&self->drag_row, view);
		self->drag_x = x;
		self->drag_y = y;
		return FALSE;
	case LRG_UI_EVENT_MOUSE_MOVE:
	{
		gfloat top = lrg_widget_get_world_y(LRG_WIDGET(self->room_list));

		if (self->drag_row != view || self->drag_room == NULL)
			return FALSE;
		if (self->dragging != LATTICE_LRG_DRAG_ROOM && hypotf(x - self->drag_x, y - self->drag_y) < DRAG_AFTER)
			return FALSE;
		self->dragging = LATTICE_LRG_DRAG_ROOM;
		self->drag_x = x;
		self->drag_y = y;
		/* at an end of the list, there is more of it */
		if (y < top + 24.0f)
			lrg_flow_list_scroll_by(self->room_list, -14.0f, FALSE);
		else if (y > top + lrg_widget_get_height(LRG_WIDGET(self->room_list)) - 24.0f)
			lrg_flow_list_scroll_by(self->room_list, 14.0f, FALSE);
		g_free(self->drag_group);
		self->drag_group = group_under(self, x, y);
		lattice_lrg_wake(self);
		return TRUE;
	}
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
	{
		gboolean dragged = self->drag_row == view && self->dragging == LATTICE_LRG_DRAG_ROOM;
		g_autofree gchar *id = dragged ? g_steal_pointer(&self->drag_room) : NULL;
		g_autofree gchar *group = dragged ? g_steal_pointer(&self->drag_group) : NULL;
		g_autoptr(GError) error = NULL;

		if (self->drag_row == view)
			lattice_lrg_drag_cancel(self);
		if (!dragged)
			return FALSE;
		/* the list is made anew by this, and the row with it */
		if (group != NULL && g_strcmp0(lattice_room_list_model_get_group_id(self->rooms, id), group) != 0 &&
		    !lattice_app_set_room_group(self->app, id, group, &error))
			lattice_lrg_set_status(self, error->message);
		lattice_lrg_wake(self);
		return TRUE;
	}
	default:
		return FALSE;
	}
}

/* The room on its way, beside the pointer, and where it would go. */
void
lattice_lrg_sidebar_paint_dragged(
	LatticeLrgBackend *self,
	LrgPaintList      *list
){
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	g_autofree gchar *name = NULL;
	g_autofree gchar *to = NULL;
	gfloat w;

	if (self->dragging != LATTICE_LRG_DRAG_ROOM)
		return;
	/* the row went away under the pointer, which will never tell of its end */
	if (self->drag_row == NULL || self->drag_name == NULL)
	{
		lattice_lrg_drag_cancel(self);
		return;
	}
	name = self->drag_group != NULL ? lattice_room_group_name_for_id(self->drag_group) : NULL;
	to = name != NULL ? g_strdup_printf("to %s", name) : g_strdup("to where it was");
	w = MIN(260.0f, MAX(lattice_lrg_label_width(self, self->drag_name, 14.0f, LRG_FACE_BOLD),
	                    lattice_lrg_label_width(self, to, 12.0f, LRG_FACE_REGULAR))) + 28.0f;
	lattice_lrg_paint_sheet(self, list, self->drag_x + 10.0f, self->drag_y + 8.0f, w, 46.0f);
	lattice_lrg_paint_label(self, list, self->drag_name, self->drag_x + 24.0f, self->drag_y + 14.0f, w - 28.0f, 14.0f, LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_label(self, list, to, self->drag_x + 24.0f, self->drag_y + 33.0f, w - 28.0f, 12.0f, LRG_FACE_REGULAR, &dim);
}

static gboolean
row_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Row *row = view->data;
	LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(row->entry);

	if (drag_event(view, event))
		return TRUE;
	if (lrg_ui_event_get_button(event) != 0 && lrg_ui_event_get_button(event) != 1)
		return FALSE;
	if (lrg_ui_event_get_event_type(event) == LRG_UI_EVENT_MOUSE_BUTTON_DOWN)
		return TRUE;
	if (lrg_ui_event_get_event_type(event) != LRG_UI_EVENT_MOUSE_BUTTON_UP || !view->inside)
		return FALSE;
	/* a right click: what can be done with the room, or the group */
	if (lrg_ui_event_get_button(event) == 1)
	{
		g_autofree gchar *id = g_strdup(room != NULL ? lattice_room_list_item_get_room_id(room)
		                                             : lattice_lrg_sidebar_entry_get_group(row->entry));

		if (room == NULL && g_strcmp0(id, LATTICE_ROOM_GROUP_INVITES) != 0)
			lattice_lrg_open_group_menu(self, id);
		else if (room != NULL && lattice_room_list_item_get_smart_folder_id(room) == NULL)
			lattice_lrg_open_room_menu(self, id);
		return TRUE;
	}
	if (room == NULL)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_app_set_room_group_collapsed(self->app, lattice_lrg_sidebar_entry_get_group(row->entry),
		                                          !lattice_lrg_sidebar_entry_get_folded(row->entry), &error))
			lattice_lrg_set_status(self, error->message);
		lattice_lrg_sidebar_model_refresh(self->sidebar);
		return TRUE;
	}
	if (lattice_room_list_item_get_smart_folder_id(room) != NULL)
	{
		(void)lattice_commands_open_smart_folder(self->commands, lattice_room_list_item_get_smart_folder_id(room));
		return TRUE;
	}
	{
		/* opening a room may rebuild the list, and this row with it */
		g_autofree gchar *id = g_strdup(lattice_room_list_item_get_room_id(room));

		lattice_lrg_open_room(self, id);
	}
	return TRUE;
}

static const LatticeLrgViewFuncs row_funcs = { row_measure, NULL, row_paint, NULL, row_step, row_event };

static LrgWidget *
create_row(
	LrgFlowList *list,
	gpointer     item,
	gpointer     user_data
){
	LatticeLrgBackend *self = user_data;
	Row *row = g_new0(Row, 1);
	LatticeLrgView *view;

	(void)list;
	row->entry = g_object_ref(item);
	lrg_spring_init_full(&row->selected, 0.0f, (gfloat)lattice_scene_get_number(self->scene, "motion.response"),
	                     (gfloat)lattice_scene_get_number(self->scene, "motion.damping"));
	lrg_spring_init_full(&row->hover, 0.0f, 0.18f, 1.0f);
	view = lattice_lrg_view_new(self, &row_funcs, row, row_free);
	return LRG_WIDGET(view);
}

static gboolean
rebind_row(
	LrgFlowList *list,
	LrgWidget   *widget,
	gpointer     item,
	gpointer     user_data
){
	Row *row = LATTICE_LRG_VIEW(widget)->data;

	(void)list;
	(void)user_data;
	g_set_object(&row->entry, item);
	return TRUE;
}

/* ── the panel ────────────────────────────────────────────────────────── */

static void
side_layout(
	LatticeLrgView *view,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;

	if (self->room_filter == NULL || self->room_list == NULL)
		return;
	lrg_widget_allocate(LRG_WIDGET(self->room_filter), 12.0f, 12.0f, width - 24.0f, FILTER_HEIGHT);
	lrg_widget_allocate(LRG_WIDGET(self->room_list), 0.0f, FILTER_HEIGHT + 20.0f, width,
	                    MAX(0.0f, height - FILTER_HEIGHT - 28.0f));
}

static void
side_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	LrgWidget *top;
	guint first;
	guint last;

	lattice_lrg_paint_panel(self, list, x, y, width, height);
	if (self->room_list != NULL && lrg_flow_list_get_visible_range(self->room_list, &first, &last))
	{
		top = first == 0 ? lrg_flow_list_get_row(self->room_list, 0) : NULL;
		self->side_at_top = top != NULL && lrg_widget_get_y(top) > -1.0f;
	}
	if (self->sidebar != NULL && g_list_model_get_n_items(G_LIST_MODEL(self->sidebar)) == 0)
	{
		GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
		const gchar *filter = lattice_room_list_model_get_filter_text(self->rooms);

		lattice_lrg_paint_label(self, list, filter != NULL && *filter != '\0' ? "No room matches" : "No rooms yet",
		                        x + 20.0f, y + FILTER_HEIGHT + 34.0f, width - 40.0f, 13.0f, LRG_FACE_REGULAR, &dim);
	}
}

static const LatticeLrgViewFuncs side_funcs = { NULL, side_layout, side_paint, NULL, NULL, NULL };

static void
on_filter_changed(
	LrgTextInput *input,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;

	lattice_room_list_model_set_filter_text(self->rooms, lrg_text_input_get_text(input));
}

/* Enter in the filter: the first room that is left. */
static void
on_filter_submitted(
	LrgTextInput *input,
	gpointer      user_data
){
	LatticeLrgBackend *self = user_data;
	g_autofree gchar *room = g_strdup(lattice_lrg_sidebar_model_step(self->sidebar, NULL, 1));

	if (room == NULL)
		return;
	lrg_text_input_set_text(input, "");
	lattice_room_list_model_set_filter_text(self->rooms, "");
	lattice_lrg_open_room(self, room);
	lrg_canvas_set_focused_widget(self->canvas, LRG_WIDGET(self->pane->entry));
}

void
lattice_lrg_sidebar_build(
	LatticeLrgBackend *self
){
	self->side = lattice_lrg_view_new(self, &side_funcs, NULL, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->shell), LRG_WIDGET(self->side));
	g_object_unref(self->side);

	self->room_filter = lrg_text_input_new_with_placeholder("Search rooms");
	g_signal_connect(self->room_filter, "text-changed", G_CALLBACK(on_filter_changed), self);
	g_signal_connect(self->room_filter, "submitted", G_CALLBACK(on_filter_submitted), self);
	lrg_container_add_child(LRG_CONTAINER(self->side), LRG_WIDGET(self->room_filter));
	g_object_unref(self->room_filter);

	self->room_list = lrg_flow_list_new();
	lrg_flow_list_set_funcs(self->room_list, create_row, rebind_row, self, NULL);
	lrg_container_add_child(LRG_CONTAINER(self->side), LRG_WIDGET(self->room_list));
	g_object_unref(self->room_list);
}

/*
 * on_rooms_moved:
 *
 * After the list has followed the change.  It keeps the rows in place that
 * are on screen, so rooms that arrive above them (a sync, a room with a new
 * message) would push the top out of sight, and at the start the whole list
 * to its end.  Somebody at the top stays there.
 */
static void
on_rooms_moved(
	LatticeLrgBackend *self
){
	if (self->side_at_top && g_list_model_get_n_items(G_LIST_MODEL(self->sidebar)) > 0)
		lrg_flow_list_scroll_to(self->room_list, 0, 0.0f, FALSE);
	lattice_lrg_wake(self);
}

/* Follows another account's rooms. */
void
lattice_lrg_sidebar_rebind(
	LatticeLrgBackend *self
){
	g_clear_object(&self->sidebar);
	self->sidebar = lattice_lrg_sidebar_model_new(self->rooms);
	self->side_at_top = TRUE;
	lrg_flow_list_set_model(self->room_list, G_LIST_MODEL(self->sidebar));
	g_signal_connect_object(self->sidebar, "items-changed", G_CALLBACK(on_rooms_moved), self,
	                        G_CONNECT_SWAPPED | G_CONNECT_AFTER);
	lattice_lrg_wake(self);
}

/* Scrolls the open room's row into view when it is not. */
void
lattice_lrg_sidebar_reveal(
	LatticeLrgBackend *self
){
	gint row = lattice_lrg_sidebar_model_find_room(self->sidebar, self->pane->room_id);
	guint first;
	guint last;

	if (row >= 0 && lrg_flow_list_get_visible_range(self->room_list, &first, &last) &&
	    ((guint)row <= first || (guint)row >= last))
	{
		self->side_at_top = FALSE;
		lrg_flow_list_scroll_to(self->room_list, (guint)row, 0.5f, TRUE);
	}
}
