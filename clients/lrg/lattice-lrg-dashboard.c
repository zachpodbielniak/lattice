/* lattice-lrg-dashboard.c - the home screen: widgets on a grid
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What a pane shows while no room is open in it.  The library's
 * LatticeDashboard has the widgets, where each one is, and where they go
 * when one is moved; it is kept with the account.  In a window too narrow
 * for the grid they are one below another.
 *
 * Only widgets that were drawn are told that they are seen: under the lock,
 * behind an open room or scrolled away none of them asks anything of a
 * server.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <string.h>

#define ROW_HEIGHT (150.0f)
#define BAR        (44.0f)
#define PAD        (16.0f)
#define HEAD       (34.0f)
#define MIN_COLUMN (150.0f)

enum
{
	HIT_BOARD,
	HIT_ADD,
	HIT_EDIT,
	HIT_MENU,
	HIT_ROW,
	HIT_CARD,
	HIT_SETTINGS
};

/* How one pane has it: two may show it, in sizes of their own. */
typedef struct
{
	gfloat scroll;
	gfloat left;       /* where the grid begins, as it was drawn */
	gfloat top;
	gfloat column;     /* a column with its gap; 0 while they are one below another */
	gfloat content;
} Home;

static LatticeDashboardBoard *
board_of(
	LatticeLrgBackend *self
){
	return lattice_dashboard_get_active(lattice_app_get_dashboard(self->app));
}

/* ── who is seen ──────────────────────────────────────────────────────── */

static void
hide(
	LatticeLrgDashboard   *d,
	LatticeWidgetInstance *widget
){
	g_signal_handlers_disconnect_by_data(widget, d->self);
	/* a page of it goes on, and says so itself when it closes */
	if (!lattice_lrg_widget_has_page(d->self, widget))
		lattice_widget_instance_set_visible(widget, FALSE);
}

/* The widgets of the last frame are seen, the others are not any more. */
static void
settle(
	LatticeLrgDashboard *d
){
	GHashTableIter iter;
	gpointer widget;

	g_hash_table_iter_init(&iter, d->shown);
	while (g_hash_table_iter_next(&iter, &widget, NULL))
		if (!g_hash_table_contains(d->drawn, widget))
		{
			hide(d, widget);
			g_hash_table_iter_remove(&iter);
		}
	g_hash_table_iter_init(&iter, d->drawn);
	while (g_hash_table_iter_next(&iter, &widget, NULL))
		if (g_hash_table_add(d->shown, g_object_ref(widget)))
		{
			g_signal_connect_swapped(widget, "changed", G_CALLBACK(lattice_lrg_wake), d->self);
			lattice_widget_instance_set_visible(widget, TRUE);
		}
	g_hash_table_remove_all(d->drawn);
}

/* Whether some pane has no room, and so shows it. */
static gboolean
on_screen(
	LatticeLrgBackend *self
){
	guint i;

	if (self->app == NULL || lattice_lrg_is_locked(self))
		return FALSE;
	if (self->width < LATTICE_LRG_NARROW || (self->has_window && (IsWindowHidden() || IsWindowMinimized())))
		return FALSE;
	for (i = 0; i < self->panes->len; i++)
		if (((LatticeLrgPane *)g_ptr_array_index(self->panes, i))->controller == NULL)
			return TRUE;
	return FALSE;
}

/* After a frame, and when the lock closes. */
void
lattice_lrg_dashboard_settle(
	LatticeLrgBackend *self
){
	lattice_lrg_info_settle(self);
	if (self->dashboard == NULL)
		return;
	if (!on_screen(self))
		g_hash_table_remove_all(self->dashboard->drawn);
	else if (!self->dashboard->painted)
		return;
	self->dashboard->painted = FALSE;
	settle(self->dashboard);
}

/* A page that showed @widget closed, and told it that nobody looks: the next
 * frame tells it again if its card is still there. */
void
lattice_lrg_dashboard_forget(
	LatticeLrgBackend     *self,
	LatticeWidgetInstance *widget
){
	lattice_lrg_info_forget(self, widget);
	if (self->dashboard == NULL || !g_hash_table_contains(self->dashboard->shown, widget))
		return;
	g_signal_handlers_disconnect_by_data(widget, self);
	g_hash_table_remove(self->dashboard->shown, widget);
	lattice_lrg_wake(self);
}

static LatticeLrgDashboard *
dashboard_of(
	LatticeLrgBackend *self
){
	LatticeLrgDashboard *d = self->dashboard;

	if (d != NULL)
		return d;
	d = g_new0(LatticeLrgDashboard, 1);
	d->self = self;
	d->shown = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	d->drawn = g_hash_table_new_full(NULL, NULL, g_object_unref, NULL);
	self->dashboard = d;
	g_signal_connect_swapped(lattice_app_get_dashboard(self->app), "changed", G_CALLBACK(lattice_lrg_wake), self);
	return d;
}

void
lattice_lrg_dashboard_clear(
	LatticeLrgBackend *self
){
	LatticeLrgDashboard *d = g_steal_pointer(&self->dashboard);

	if (d == NULL)
		return;
	g_hash_table_remove_all(d->drawn);
	settle(d);
	g_signal_handlers_disconnect_by_data(lattice_app_get_dashboard(self->app), self);
	g_hash_table_unref(d->shown);
	g_hash_table_unref(d->drawn);
	g_free(d->cursor);
	g_free(d->dragged);
	g_free(d);
}

/* ── drawing ──────────────────────────────────────────────────────────── */

/* One below another they keep the grid's order. */
static gint
by_place(
	gconstpointer a,
	gconstpointer b
){
	guint ac;
	guint ar;
	guint bc;
	guint br;

	lattice_widget_instance_get_geometry(*(LatticeWidgetInstance * const *)a, &ac, &ar, NULL, NULL);
	lattice_widget_instance_get_geometry(*(LatticeWidgetInstance * const *)b, &bc, &br, NULL, NULL);
	return ar != br ? (ar < br ? -1 : 1) : ac < bc ? -1 : ac > bc ? 1 : 0;
}

static void
paint_card(
	LatticeLrgView        *view,
	LrgPaintList          *list,
	LatticeWidgetInstance *widget,
	gfloat                 x,
	gfloat                 y,
	gfloat                 width,
	gfloat                 height
){
	LatticeLrgBackend *self = view->lattice;
	LatticeLrgDashboard *d = self->dashboard;
	const LatticeLrgPalette *p = &self->palette;
	const gchar *id = lattice_widget_instance_get_id(widget);
	LatticeWidgetState state = lattice_widget_instance_get_state(widget);
	gboolean chosen = g_strcmp0(d->cursor, id) == 0;
	GrlColor bg = lattice_lrg_color(p->text, 0.05);
	GrlColor line = lattice_lrg_color(chosen ? p->highlight : p->dim, chosen ? 0.9 : 0.25);
	GrlColor fg = lattice_lrg_color(p->text, 1.0);
	GrlColor warn = lattice_lrg_color(p->warning, 1.0);
	gfloat right = x + width - 14.0f;

	lrg_paint_list_rect(list, x, y, width, height, 14.0f, &bg);
	lrg_paint_list_border(list, x, y, width, height, 14.0f, chosen || g_strcmp0(d->dragged, id) == 0 ? 2.0f : 1.0f, &line);
	(void)lattice_lrg_view_hit(view, x, y, width, HEAD, HIT_CARD, id);
	lattice_lrg_paint_button(view, list, LRG_ICON_MENU, NULL, right - 24.0f, y + 6.0f, 26.0f, 26.0f, FALSE, HIT_SETTINGS);
	/* the button has no text of its own to say whose it is */
	{
		LatticeLrgHit *hit = &g_array_index(view->hits, LatticeLrgHit, view->hits->len - 1);

		g_free(hit->data);
		hit->data = g_strdup(id);
	}
	right -= 34.0f;
	if (state == LATTICE_WIDGET_STATE_LOADING)
	{
		GrlColor dot = lattice_lrg_color(p->highlight, self->effects.animations ? 0.5 + 0.5 * sin(self->clock * 5.0) : 0.8);

		lrg_paint_list_circle(list, right - 4.0f, y + 19.0f, 4.0f, &dot);
		right -= 16.0f;
	}
	else if (state == LATTICE_WIDGET_STATE_STALE)
	{
		lrg_paint_list_icon(list, LRG_ICON_WARNING, right - 14.0f, y + 12.0f, 14.0f, 1.7f, &warn);
		right -= 20.0f;
	}
	lattice_lrg_paint_label(self, list, lattice_widget_instance_get_title(widget), x + 14.0f, y + 10.0f, right - x - 20.0f, 14.0f,
	                        LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_widget(view, list, widget, x + 14.0f, y + HEAD + 4.0f, width - 28.0f, height - HEAD - 14.0f, HIT_ROW);
}

static void
home_paint(
	LatticeLrgView *view,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	gfloat          height
){
	LatticeLrgBackend *self = view->lattice;
	LatticeLrgDashboard *d = dashboard_of(self);
	Home *at = view->data;
	LatticeDashboardBoard *board = board_of(self);
	GListModel *widgets = board != NULL ? lattice_dashboard_board_get_widgets(board) : NULL;
	guint n = widgets != NULL ? g_list_model_get_n_items(widgets) : 0;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	g_autoptr(GPtrArray) sorted = g_ptr_array_new_with_free_func(g_object_unref);
	guint columns = board != NULL ? MAX(1u, lattice_dashboard_board_get_columns(board)) : 1;
	gfloat gap = 12.0f;
	gfloat area = y + BAR;
	gfloat room = height - BAR - 8.0f;
	gfloat inner = width - PAD * 2.0f;
	gfloat each = (inner - gap * (gfloat)(columns - 1)) / (gfloat)columns;
	gboolean stacked = each < MIN_COLUMN;
	gfloat below = 0.0f;
	guint i;

	d->painted = TRUE;
	if (board == NULL || room < 40.0f)
		return;
	/* its name, and what can be done with it */
	if (lattice_lrg_view_hit(view, x + PAD - 8.0f, y + 6.0f,
	                         lattice_lrg_label_width(self, lattice_dashboard_board_get_name(board), 19.0f, LRG_FACE_BOLD) + 16.0f, 32.0f,
	                         HIT_BOARD, NULL))
		lattice_lrg_paint_selection(self, list, x + PAD - 8.0f, y + 6.0f,
		                            lattice_lrg_label_width(self, lattice_dashboard_board_get_name(board), 19.0f, LRG_FACE_BOLD) + 16.0f,
		                            32.0f, 0.4);
	lattice_lrg_paint_label(self, list, lattice_dashboard_board_get_name(board), x + PAD, y + 11.0f, inner - 130.0f, 19.0f,
	                        LRG_FACE_BOLD, &fg);
	lattice_lrg_paint_button(view, list, LRG_ICON_MENU, NULL, x + width - PAD - 30.0f, y + 6.0f, 32.0f, 32.0f, FALSE, HIT_MENU);
	lattice_lrg_paint_button(view, list, LRG_ICON_NONE, d->editing ? "Done" : "Arrange", x + width - PAD - 118.0f, y + 6.0f, 80.0f, 32.0f,
	                         d->editing, HIT_EDIT);
	lattice_lrg_paint_button(view, list, LRG_ICON_PLUS, NULL, x + width - PAD - 156.0f, y + 6.0f, 32.0f, 32.0f, FALSE, HIT_ADD);
	if (n == 0)
	{
		lattice_lrg_paint_label(self, list, "Nothing here yet: add a widget, or open a room.", x + PAD, area + 20.0f, inner, 14.0f,
		                        LRG_FACE_REGULAR, &dim);
		return;
	}
	for (i = 0; i < n; i++)
		g_ptr_array_add(sorted, g_list_model_get_item(widgets, i));
	g_ptr_array_sort(sorted, by_place);

	at->scroll = CLAMP(at->scroll, 0.0f, MAX(0.0f, at->content - room));
	at->left = x + PAD;
	at->top = area - at->scroll;
	at->column = stacked ? 0.0f : each + gap;
	at->content = 0.0f;
	lrg_paint_list_push_clip(list, x, area, width, room);
	view->clip_top = area;
	view->clip_bottom = area + room;
	for (i = 0; i < n; i++)
	{
		LatticeWidgetInstance *widget = g_ptr_array_index(sorted, i);
		guint c;
		guint r;
		guint w;
		guint h;
		gfloat cx;
		gfloat cy;
		gfloat cw;
		gfloat ch;

		lattice_widget_instance_get_geometry(widget, &c, &r, &w, &h);
		h = MAX(h, 1);
		ch = (gfloat)h * ROW_HEIGHT + (gfloat)(h - 1) * gap;
		if (stacked)
		{
			cx = x + PAD;
			cw = inner;
			cy = below;
			below += ch + gap;
		}
		else
		{
			cx = x + PAD + (gfloat)c * (each + gap);
			cw = (gfloat)w * each + (gfloat)(MAX(w, 1) - 1) * gap;
			cy = (gfloat)r * (ROW_HEIGHT + gap);
		}
		at->content = MAX(at->content, cy + ch + gap);
		cy += area - at->scroll;
		if (cy + ch <= area || cy >= area + room)
			continue;
		g_hash_table_add(d->drawn, g_object_ref(widget));
		/* one that is dragged goes with the pointer */
		if (g_strcmp0(d->dragged, lattice_widget_instance_get_id(widget)) == 0)
			paint_card(view, list, widget, self->pointer_x - 40.0f, self->pointer_y - HEAD * 0.5f, cw, ch);
		else
			paint_card(view, list, widget, cx, cy, cw, ch);
	}
	view->clip_top = view->clip_bottom = 0.0f;
	lrg_paint_list_pop_clip(list);
	if (at->content > room)
	{
		GrlColor bar = lattice_lrg_color(self->palette.dim, 0.45);
		gfloat h = MAX(24.0f, room * room / at->content);

		lrg_paint_list_rect(list, x + width - 7.0f, area + (room - h) * at->scroll / (at->content - room), 3.0f, h, 1.5f, &bar);
	}
}

/* ── what it does ─────────────────────────────────────────────────────── */

static LatticeWidgetInstance *
cursor_widget(
	LatticeLrgBackend *self
){
	LatticeDashboardBoard *board = board_of(self);

	return board != NULL && self->dashboard != NULL && self->dashboard->cursor != NULL
	       ? lattice_dashboard_board_lookup(board, self->dashboard->cursor) : NULL;
}

static void
set_cursor(
	LatticeLrgDashboard   *d,
	Home                  *at,
	LatticeWidgetInstance *widget
){
	guint r;
	guint h;
	gfloat top;

	g_free(d->cursor);
	d->cursor = g_strdup(lattice_widget_instance_get_id(widget));
	/* into view, as the grid has it */
	lattice_widget_instance_get_geometry(widget, NULL, &r, NULL, &h);
	top = (gfloat)r * (ROW_HEIGHT + 12.0f);
	if (at->column > 0.0f)
		at->scroll = CLAMP(at->scroll, top + (gfloat)h * (ROW_HEIGHT + 12.0f) - MAX(200.0f, (gfloat)d->self->height - 200.0f), top);
	lattice_lrg_wake(d->self);
}

static gboolean
home_event(
	LatticeLrgView   *view,
	const LrgUIEvent *event
){
	LatticeLrgBackend *self = view->lattice;
	LatticeLrgDashboard *d = dashboard_of(self);
	Home *at = view->data;
	LatticeDashboardBoard *board = board_of(self);
	const LatticeLrgHit *hit;
	g_autofree gchar *data = NULL;
	gint id;

	if (board == NULL)
		return FALSE;
	switch (lrg_ui_event_get_event_type(event))
	{
	case LRG_UI_EVENT_SCROLL:
		at->scroll -= lrg_ui_event_get_scroll_y(event) * 60.0f;
		lattice_lrg_wake(self);
		return TRUE;
	case LRG_UI_EVENT_MOUSE_BUTTON_DOWN:
		hit = lattice_lrg_view_hit_at(view, lrg_ui_event_get_x(event), lrg_ui_event_get_y(event));
		if (d->editing && at->column > 0.0f && hit != NULL && hit->id == HIT_CARD)
		{
			g_free(d->dragged);
			d->dragged = g_strdup(hit->data);
			lattice_lrg_wake(self);
			return TRUE;
		}
		break;
	case LRG_UI_EVENT_MOUSE_MOVE:
		if (d->dragged != NULL)
			lattice_lrg_wake(self);
		return d->dragged != NULL;
	case LRG_UI_EVENT_MOUSE_BUTTON_UP:
		if (d->dragged != NULL)
		{
			g_autofree gchar *moved = g_steal_pointer(&d->dragged);
			gfloat c = (lrg_ui_event_get_x(event) - 40.0f - at->left) / at->column;
			gfloat r = (lrg_ui_event_get_y(event) - at->top) / (ROW_HEIGHT + 12.0f);

			view->pressed = -1;
			(void)lattice_dashboard_board_move(board, moved, (guint)CLAMP(roundf(c), 0.0f, 64.0f), (guint)CLAMP(floorf(r), 0.0f, 1000.0f));
			lattice_lrg_wake(self);
			return TRUE;
		}
		break;
	default:
		break;
	}
	hit = lattice_lrg_view_clicked(view, event);
	if (hit == NULL)
		return FALSE;
	id = hit->id;
	data = g_strdup(hit->data);
	switch (id)
	{
	case HIT_BOARD:
		lattice_lrg_dashboard_next(self);
		break;
	case HIT_ADD:
		lattice_lrg_open_widget_add(self, NULL);
		break;
	case HIT_EDIT:
		lattice_lrg_dashboard_edit(self);
		break;
	case HIT_MENU:
		lattice_lrg_open_dashboard_menu(self);
		break;
	case HIT_SETTINGS:
	case HIT_CARD:
	{
		LatticeWidgetInstance *widget = data != NULL ? lattice_dashboard_board_lookup(board, data) : NULL;

		if (widget == NULL)
			break;
		set_cursor(d, at, widget);
		if (id == HIT_SETTINGS)
			lattice_lrg_open_widget_settings(self, widget, NULL);
		else if (!d->editing)
			lattice_lrg_open_widget(self, widget);
		break;
	}
	case HIT_ROW:
	{
		gchar *space = data != NULL ? strrchr(data, ' ') : NULL;
		LatticeWidgetInstance *widget;

		if (space == NULL)
			break;
		*space = '\0';
		widget = lattice_dashboard_board_lookup(board, data);
		if (widget != NULL)
			lattice_lrg_widget_do(self, widget, lattice_lrg_widget_action_at(widget, (guint)atoi(space + 1)));
		break;
	}
	default:
		break;
	}
	return TRUE;
}

static const LatticeLrgViewFuncs home_funcs = { NULL, NULL, home_paint, NULL, NULL, home_event };

LatticeLrgView *
lattice_lrg_dashboard_view_new(
	LatticeLrgPane *pane
){
	LatticeLrgView *view = lattice_lrg_view_new(pane->self, &home_funcs, g_new0(Home, 1), g_free);

	view->pane = pane;
	return view;
}

void
lattice_lrg_dashboard_next(
	LatticeLrgBackend *self
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);
	GListModel *boards = lattice_dashboard_get_boards(dashboard);
	LatticeDashboardBoard *now = lattice_dashboard_get_active(dashboard);
	guint n = g_list_model_get_n_items(boards);
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(boards, i);

		if (board == now)
		{
			g_autoptr(LatticeDashboardBoard) next = g_list_model_get_item(boards, (i + 1) % n);

			(void)lattice_dashboard_set_active(dashboard, lattice_dashboard_board_get_id(next));
			break;
		}
	}
	if (n < 2)
		lattice_lrg_set_status(self, "There is only one dashboard");
	lattice_lrg_wake(self);
}

void
lattice_lrg_dashboard_edit(
	LatticeLrgBackend *self
){
	LatticeLrgDashboard *d = dashboard_of(self);

	d->editing = !d->editing;
	g_clear_pointer(&d->dragged, g_free);
	lattice_lrg_set_status(self, d->editing ? "Drag the cards by their titles" : "Done");
}

void
lattice_lrg_dashboard_refresh(
	LatticeLrgBackend *self
){
	LatticeDashboardBoard *board = board_of(self);
	guint i;

	for (i = 0; board != NULL && i < g_list_model_get_n_items(lattice_dashboard_board_get_widgets(board)); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(lattice_dashboard_board_get_widgets(board), i);

		lattice_widget_instance_refresh(widget);
	}
}

static void
on_take_away(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autofree gchar *id = user_data;
	LatticeDashboardBoard *board = board_of(self);

	if (yes && board != NULL && !lattice_dashboard_board_remove(board, id))
		lattice_lrg_set_status(self, "It is not on this dashboard any more");
	lattice_lrg_wake(self);
}

/*
 * lattice_lrg_dashboard_key:
 *
 * Keys while the focused pane shows it: the arrows and h j k l choose a
 * widget, Enter opens it, e its settings, r looks again, a adds one, d takes
 * the chosen one away after a question.  Others are the profile's.
 */
gboolean
lattice_lrg_dashboard_key(
	LatticeLrgBackend *self,
	const gchar       *key
){
	LatticeDashboardBoard *board;
	LatticeWidgetInstance *at;
	LatticeWidgetInstance *next = NULL;
	gint dx = strcmp(key, "Left") == 0 || strcmp(key, "h") == 0 ? -1 : strcmp(key, "Right") == 0 || strcmp(key, "l") == 0 ? 1 : 0;
	gint dy = strcmp(key, "Up") == 0 || strcmp(key, "k") == 0 ? -1 : strcmp(key, "Down") == 0 || strcmp(key, "j") == 0 ? 1 : 0;

	if (self->pane->controller != NULL || !on_screen(self) || lrg_canvas_get_focused_widget(self->canvas) != NULL || (board = board_of(self)) == NULL)
		return FALSE;
	at = cursor_widget(self);
	if (dx != 0 || dy != 0)
	{
		next = lattice_dashboard_board_find_neighbour(board, at != NULL ? self->dashboard->cursor : NULL, dx, dy);
		if (next != NULL)
			set_cursor(dashboard_of(self), self->pane->home->data, next);
		return TRUE;
	}
	if (strcmp(key, "a") == 0)
	{
		lattice_lrg_open_widget_add(self, NULL);
		return TRUE;
	}
	if (at == NULL)
		return FALSE;
	if (strcmp(key, "RET") == 0)
		lattice_lrg_open_widget(self, at);
	else if (strcmp(key, "e") == 0)
		lattice_lrg_open_widget_settings(self, at, NULL);
	else if (strcmp(key, "r") == 0)
		lattice_widget_instance_refresh(at);
	else if (strcmp(key, "d") == 0 || strcmp(key, "Delete") == 0)
		lattice_lrg_ask_text(self, "Remove this widget?", lattice_widget_instance_get_title(at), "Remove", on_take_away,
		                     g_strdup(lattice_widget_instance_get_id(at)), g_free);
	else
		return FALSE;
	return TRUE;
}

/* ── the dashboards themselves ────────────────────────────────────────── */

static void
menu_fill(
	LatticeLrgForm *form
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(form->self->app);
	GListModel *boards = lattice_dashboard_get_boards(dashboard);
	LatticeDashboardBoard *now = lattice_dashboard_get_active(dashboard);
	g_autofree gchar *columns = g_strdup_printf("%u", lattice_dashboard_board_get_columns(now));
	LatticeWidgetInstance *at = cursor_widget(form->self);
	LatticeLrgFormRow *row;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(boards); i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(boards, i);
		g_autofree gchar *id = g_strconcat("board:", lattice_dashboard_board_get_id(board), NULL);

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_dashboard_board_get_name(board), NULL,
		                           board == now ? "shown" : NULL);
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "new", "A new dashboard", NULL, NULL);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "The one that is shown", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "name", "Name", NULL, lattice_dashboard_board_get_name(now));
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "columns", "Columns", NULL, columns);
	row->min = 1.0;
	row->max = 12.0;
	row->step = 1.0;
	if (at != NULL)
	{
		g_autofree gchar *title = g_strdup_printf("Size of \xe2\x80\x9c%s\xe2\x80\x9d", lattice_widget_instance_get_title(at));
		g_autofree gchar *wide = NULL;
		g_autofree gchar *tall = NULL;
		guint w;
		guint h;

		lattice_widget_instance_get_geometry(at, NULL, NULL, &w, &h);
		wide = g_strdup_printf("%u", w);
		tall = g_strdup_printf("%u", h);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, title, NULL);
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "wide", "Columns wide", NULL, wide);
		row->min = 1.0;
		row->max = (gdouble)lattice_dashboard_board_get_columns(now);
		row->step = 1.0;
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "tall", "Rows tall", NULL, tall);
		row->min = 1.0;
		row->max = 6.0;
		row->step = 1.0;
	}
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "remove", "Remove this dashboard", "Its widgets go with it.",
	                           "Remove\xe2\x80\xa6");
	row->danger = TRUE;
	row->enabled = g_list_model_get_n_items(boards) > 1;
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "reset", "Back to how it came",
	                           "Every dashboard, and the widgets of rooms.", "Reset\xe2\x80\xa6");
	row->danger = TRUE;
}

static void
menu_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(form->self->app);
	LatticeDashboardBoard *now = lattice_dashboard_get_active(dashboard);
	LatticeWidgetInstance *at = cursor_widget(form->self);
	g_autoptr(GError) error = NULL;
	guint w = 1;
	guint h = 1;

	if (at != NULL)
		lattice_widget_instance_get_geometry(at, NULL, NULL, &w, &h);
	if (strcmp(id, "new") == 0 && *value != '\0')
	{
		LatticeDashboardBoard *made = lattice_dashboard_add_board(dashboard, value, &error);

		if (made != NULL)
			(void)lattice_dashboard_set_active(dashboard, lattice_dashboard_board_get_id(made));
	}
	else if (strcmp(id, "name") == 0)
		(void)lattice_dashboard_board_rename(now, value, &error);
	else if (strcmp(id, "columns") == 0)
		lattice_dashboard_board_set_columns(now, (guint)CLAMP(atoi(value), 1, 12));
	else if (strcmp(id, "wide") == 0 && at != NULL)
		(void)lattice_dashboard_board_resize(now, lattice_widget_instance_get_id(at), (guint)MAX(1, atoi(value)), h);
	else if (strcmp(id, "tall") == 0 && at != NULL)
		(void)lattice_dashboard_board_resize(now, lattice_widget_instance_get_id(at), w, (guint)MAX(1, atoi(value)));
	if (error != NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static void
on_reset(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	(void)user_data;
	if (yes)
		lattice_dashboard_reset(lattice_app_get_dashboard(self->app));
	lattice_lrg_close_forms(self);
}

static void
on_remove(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autofree gchar *id = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && !lattice_dashboard_remove_board(lattice_app_get_dashboard(self->app), id, &error))
		lattice_lrg_set_status(self, error->message);
	lattice_lrg_close_forms(self);
}

static void
menu_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(form->self->app);
	LatticeDashboardBoard *now = lattice_dashboard_get_active(dashboard);

	if (g_str_has_prefix(id, "board:"))
	{
		(void)lattice_dashboard_set_active(dashboard, id + 6);
		lattice_lrg_close_form(form);
	}
	else if (strcmp(id, "remove") == 0)
		lattice_lrg_ask_full(form, "Remove this dashboard?", lattice_dashboard_board_get_name(now), "Remove", on_remove,
		                     g_strdup(lattice_dashboard_board_get_id(now)), g_free);
	else if (strcmp(id, "reset") == 0)
		lattice_lrg_ask_full(form, "Reset every dashboard?", "Yours, and the widgets you put into rooms, are lost.", "Reset", on_reset,
		                     NULL, NULL);
}

static const LatticeLrgFormFuncs menu_funcs = {
	.name = "dashboard", .fill = menu_fill, .set = menu_set, .act = menu_act
};

void
lattice_lrg_open_dashboard_menu(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = lattice_lrg_open_form(self, &menu_funcs, "Dashboards", NULL, NULL);

	if (form != NULL)
		form->small = TRUE;
}
