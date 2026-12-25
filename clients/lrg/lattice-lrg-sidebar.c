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

	if (room == NULL)
	{
		heading_paint(self, row->entry, list, x, y, width);
		return;
	}
	flags = lattice_room_list_item_get_flags(room);
	unread = lattice_room_list_item_get_unread_count(room);
	highlights = lattice_room_list_item_get_highlight_count(room);
	lattice_lrg_paint_selection(self, list, x + 6.0f, y + 2.0f, width - 12.0f, height - 4.0f,
	                            MAX(row->selected.value, row->hover.value * 0.45f));
	if (lattice_config_get_boolean(self->config, "ui.show_avatars"))
	{
		lattice_lrg_paint_avatar(self, list, lattice_room_list_item_get_room_id(room),
		                         lattice_room_list_item_get_name(room), lattice_room_list_item_get_avatar_mxc(room),
		                         x + 16.0f + slide, y + 10.0f, 38.0f);
		text = x + 66.0f + slide;
	}
	else
		text = x + 20.0f + slide;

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
	lattice_lrg_paint_label(self, list, lattice_room_list_item_get_name(room), text, y + 10.0f, right - text, 14.0f,
	                        unread > 0 ? LRG_FACE_BOLD : LRG_FACE_REGULAR, &fg);

	right = x + width - 14.0f;
	if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		GrlColor c = lattice_lrg_color(p->highlight, 1.0);
		gfloat w = lattice_lrg_label_width(self, "Invite", 11.0f, LRG_FACE_BOLD) + 14.0f;

		lrg_paint_list_border(list, right - w, y + 31.0f, w, 18.0f, 9.0f, 1.0f, &c);
		lattice_lrg_paint_label(self, list, "Invite", right - w + 7.0f, y + 33.0f, 0.0f, 11.0f, LRG_FACE_BOLD, &c);
		right -= w + 8.0f;
	}
	else if (unread > 0)
		right -= lattice_lrg_paint_badge(self, list, unread, highlights > 0, right, y + 40.0f) + 8.0f;
	under = lattice_room_list_item_get_last_message(room);
	lattice_lrg_paint_label(self, list, under, text, y + 31.0f, right - text, 12.0f, LRG_FACE_REGULAR, &dim);
}

static gboolean
row_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	Row *row = view->data;
	LatticeRoomListItem *room = lattice_lrg_sidebar_entry_get_room(row->entry);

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

	lattice_lrg_paint_panel(self, list, x, y, width, height);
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

/* Follows another account's rooms. */
void
lattice_lrg_sidebar_rebind(
	LatticeLrgBackend *self
){
	g_clear_object(&self->sidebar);
	self->sidebar = lattice_lrg_sidebar_model_new(self->rooms);
	g_signal_connect_object(self->sidebar, "items-changed", G_CALLBACK(lattice_lrg_wake), self, G_CONNECT_SWAPPED);
	lrg_flow_list_set_model(self->room_list, G_LIST_MODEL(self->sidebar));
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
		lrg_flow_list_scroll_to(self->room_list, (guint)row, 0.5f, TRUE);
}
