/* lattice-gtk-dashboard.c - the home screen: a grid of widgets
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The dashboard is what the main pane shows when no room is open (at
 * start, with ui.start_page dashboard, and after Home).  It draws the
 * library's LatticeDashboard:
 *
 *   - a bar: the dashboard's name as a drop-down (switch between them),
 *     "Add widget", the edit toggle (drag cards to move them), a menu (new
 *     dashboard, rename, columns, reset, remove);
 *   - a GtkGrid of widget cards (lattice-gtk-widget-view.c) placed where
 *     the library says (column, row, width, height): packing, overlaps and
 *     storing the layout are the library's;
 *   - in the normal state, a keyboard cursor on one card: h j k l move it
 *     (the library's nearest neighbour), RET or e opens its settings, r
 *     refreshes it, d d removes it, a adds a widget.
 *
 * Cards keep their widget objects across redraws (a reload from another
 * device keeps the same objects, and the cards follow them), and only
 * cards on screen are mapped, so only those widgets refresh.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* the height of one grid row, in pixels, and the gaps */
#define ROW_HEIGHT (150)
#define GAP (12)
/* what the bar of a widget's card needs of one column */
#define COLUMN_MIN (212)

struct _LatticeGtkDashboard
{
	LatticeGtkBackend     *backend;
	LatticeDashboard      *dashboard;  /* the app's */
	LatticeDashboardBoard *board;      /* ref: the one drawn */
	gulong                 dashboard_changed_id;
	gulong                 board_changed_id;
	GtkWidget             *root;       /* ref (it moves between panes) */
	GtkWidget             *boards;     /* GtkDropDown */
	GtkStringList         *names;
	gboolean               quiet;      /* filling the drop-down */
	GtkWidget             *edit;       /* GtkToggleButton */
	GtkWidget             *stack;      /* "grid" | "empty" */
	GtkWidget             *grid;
	GHashTable            *cards;      /* LatticeWidgetInstance* -> card (ref) */
	gchar                 *cursor;     /* the card the keys act on */
	gboolean               pending_d;  /* the first d of d d */
	AdwBreakpoint         *tight_at;   /* the root's: the columns do not fit it */
	guint                  tight_columns; /* how many that was set for */
	gboolean               collapsed;  /* the window is a phone's */
	gboolean               tight;      /* the pane is too narrow for the columns */
	gboolean               narrow;     /* one column: either of the two */
};

static void rebuild(LatticeGtkDashboard *view);
static GdkContentProvider *on_drag_prepare(GtkDragSource *source, gdouble x, gdouble y, gpointer user_data);

/* ── the cursor ──────────────────────────────────────────────────────── */

static GtkWidget *
card_of(
	LatticeGtkDashboard *view,
	const gchar         *widget_id
){
	LatticeWidgetInstance *w = widget_id != NULL && view->board != NULL
	                           ? lattice_dashboard_board_lookup(view->board, widget_id) : NULL;

	return w != NULL ? g_hash_table_lookup(view->cards, w) : NULL;
}

static void
set_cursor(
	LatticeGtkDashboard *view,
	const gchar         *widget_id
){
	GtkWidget *old = card_of(view, view->cursor);
	GtkWidget *card;

	if (old != NULL)
		gtk_widget_remove_css_class(old, "lattice-widget-cursor");
	g_free(view->cursor);
	view->cursor = g_strdup(widget_id);
	card = card_of(view, view->cursor);
	if (card != NULL)
	{
		gtk_widget_add_css_class(card, "lattice-widget-cursor");
		gtk_widget_grab_focus(card);
	}
}

/* cards get a drag source as they are made (edit mode decides) */
static void
add_drag(
	LatticeGtkDashboard *view,
	GtkWidget           *card
){
	GtkDragSource *source;

	if (g_object_get_data(G_OBJECT(card), "lattice-drag") != NULL)
		return;
	source = gtk_drag_source_new();
	gtk_drag_source_set_actions(source, GDK_ACTION_MOVE);
	g_signal_connect(source, "prepare", G_CALLBACK(on_drag_prepare), view);
	gtk_widget_add_controller(card, GTK_EVENT_CONTROLLER(source));
	g_object_set_data(G_OBJECT(card), "lattice-drag", GINT_TO_POINTER(1));
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* reading order: by row, then by column */
static gint
compare_places(
	gconstpointer a,
	gconstpointer b
){
	LatticeWidgetInstance *one = *(LatticeWidgetInstance * const *)a;
	LatticeWidgetInstance *two = *(LatticeWidgetInstance * const *)b;
	guint c1;
	guint r1;
	guint c2;
	guint r2;

	lattice_widget_instance_get_geometry(one, &c1, &r1, NULL, NULL);
	lattice_widget_instance_get_geometry(two, &c2, &r2, NULL, NULL);
	if (r1 != r2)
		return r1 < r2 ? -1 : 1;
	return c1 < c2 ? -1 : (c1 > c2 ? 1 : 0);
}

/* From which width on the board's columns fit: a pane between the room list
 * and a side pane, or a phone on its side, is narrower than its window. */
static void
set_tight_at(
	LatticeGtkDashboard *view
){
	guint columns = view->board != NULL ? lattice_dashboard_board_get_columns(view->board) : 1;

	if (columns == view->tight_columns)
		return;
	view->tight_columns = columns;
	adw_breakpoint_set_condition(view->tight_at, adw_breakpoint_condition_new_length(
	                                 ADW_BREAKPOINT_CONDITION_MAX_WIDTH,
	                                 columns > 1 ? (gdouble)(columns * COLUMN_MIN + (columns + 1) * GAP) : 1.0,
	                                 ADW_LENGTH_UNIT_SP));
}

/* the board's widgets into the grid, reusing their cards; in a narrow
 * window one below the other, in reading order, whatever their columns
 * (the board itself keeps its layout) */
static void
rebuild(
	LatticeGtkDashboard *view
){
	GListModel *widgets = view->board != NULL ? lattice_dashboard_board_get_widgets(view->board) : NULL;
	g_autoptr(GHashTable) keep = g_hash_table_new(g_direct_hash, g_direct_equal);
	GtkWidget *child;
	GHashTableIter iter;
	gpointer key;
	g_autoptr(GPtrArray) order = g_ptr_array_new_with_free_func(g_object_unref);
	guint n = widgets != NULL ? g_list_model_get_n_items(widgets) : 0;
	guint below = 0;
	guint i;

	set_tight_at(view);
	for (i = 0; i < n; i++)
		g_ptr_array_add(order, g_list_model_get_item(widgets, i));
	if (view->narrow)
		g_ptr_array_sort(order, compare_places);
	while ((child = gtk_widget_get_first_child(view->grid)) != NULL)
		gtk_grid_remove(GTK_GRID(view->grid), child);
	for (i = 0; i < n; i++)
	{
		LatticeWidgetInstance *w = g_ptr_array_index(order, i);
		GtkWidget *card = g_hash_table_lookup(view->cards, w);
		guint c;
		guint r;
		guint width;
		guint height;

		if (card == NULL)
		{
			card = lattice_gtk_widget_card_new(view->backend, w, LATTICE_GTK_WIDGET_PLACE_DASHBOARD, NULL);
			gtk_widget_set_focusable(card, TRUE);
			add_drag(view, card);
			g_hash_table_insert(view->cards, w, g_object_ref_sink(card));
		}
		lattice_widget_instance_get_geometry(w, &c, &r, &width, &height);
		if (view->narrow)
		{
			c = 0;
			r = below;
			width = 1;
			below += height;
		}
		gtk_widget_set_size_request(card, -1, (gint)(height * ROW_HEIGHT + (height - 1) * GAP));
		gtk_grid_attach(GTK_GRID(view->grid), card, (gint)c, (gint)r, (gint)width, (gint)height);
		g_hash_table_add(keep, w);
	}

	/* cards of widgets that left */
	g_hash_table_iter_init(&iter, view->cards);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		if (!g_hash_table_contains(keep, key))
			g_hash_table_iter_remove(&iter);
	gtk_stack_set_visible_child_name(GTK_STACK(view->stack), n > 0 ? "grid" : "empty");
	if (view->cursor != NULL && card_of(view, view->cursor) == NULL)
		g_clear_pointer(&view->cursor, g_free);
	else if (view->cursor != NULL)
		gtk_widget_add_css_class(card_of(view, view->cursor), "lattice-widget-cursor");
}

/* One column or the board's own columns.  Arranging needs the columns, so
 * its button goes with them. */
static void
update_narrow(
	LatticeGtkDashboard *view
){
	gboolean narrow = view->collapsed || view->tight;

	if (view->narrow == narrow)
		return;
	view->narrow = narrow;
	if (narrow)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(view->edit), FALSE);
	gtk_widget_set_visible(view->edit, !narrow);
	rebuild(view);
}

static void
on_tight(
	AdwBreakpoint *breakpoint,
	gpointer       user_data
){
	LatticeGtkDashboard *view = user_data;

	(void)breakpoint;
	view->tight = TRUE;
	update_narrow(view);
}

static void
on_wide(
	AdwBreakpoint *breakpoint,
	gpointer       user_data
){
	LatticeGtkDashboard *view = user_data;

	(void)breakpoint;
	view->tight = FALSE;
	update_narrow(view);
}

/*
 * lattice_gtk_dashboard_set_narrow:
 *
 * A narrow window, a phone's: one column.
 */
void
lattice_gtk_dashboard_set_narrow(
	LatticeGtkBackend *self,
	gboolean           narrow
){
	LatticeGtkDashboard *view = self->dashboard;

	if (view == NULL)
		return;
	view->collapsed = narrow;
	update_narrow(view);
}

static void
on_board_changed(
	LatticeDashboardBoard *board,
	gpointer               user_data
){
	(void)board;
	rebuild(user_data);
}

/* the drop-down's names and the board drawn, from the dashboards */
static void
bind_board(
	LatticeGtkDashboard *view
){
	GListModel *boards = lattice_dashboard_get_boards(view->dashboard);
	LatticeDashboardBoard *active = lattice_dashboard_get_active(view->dashboard);
	guint n = g_list_model_get_n_items(boards);
	guint selected = 0;
	guint i;

	view->quiet = TRUE;
	gtk_string_list_splice(view->names, 0, g_list_model_get_n_items(G_LIST_MODEL(view->names)), NULL);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(boards, i);

		gtk_string_list_append(view->names, lattice_dashboard_board_get_name(board));
		if (board == active)
			selected = i;
	}
	gtk_drop_down_set_selected(GTK_DROP_DOWN(view->boards), selected);
	view->quiet = FALSE;

	if (view->board != active)
	{
		if (view->board != NULL)
			g_clear_signal_handler(&view->board_changed_id, view->board);
		g_hash_table_remove_all(view->cards);
		g_set_object(&view->board, active);
		view->board_changed_id = g_signal_connect(active, "changed", G_CALLBACK(on_board_changed), view);
		g_clear_pointer(&view->cursor, g_free);
	}
	rebuild(view);
}

static void
on_dashboard_changed(
	LatticeDashboard *dashboard,
	gpointer          user_data
){
	(void)dashboard;
	bind_board(user_data);
}

static void
on_board_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkDashboard *view = user_data;
	guint selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(object));
	g_autoptr(LatticeDashboardBoard) board = NULL;

	(void)pspec;
	if (view->quiet || selected == GTK_INVALID_LIST_POSITION)
		return;
	board = g_list_model_get_item(lattice_dashboard_get_boards(view->dashboard), selected);
	if (board != NULL)
		lattice_dashboard_set_active(view->dashboard, lattice_dashboard_board_get_id(board));
}

/* ── dragging cards (edit mode) ──────────────────────────────────────── */

static GdkContentProvider *
on_drag_prepare(
	GtkDragSource *source,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkDashboard *view = user_data;
	GtkWidget *card = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
	LatticeWidgetInstance *w = lattice_gtk_widget_card_get_widget(card);

	(void)x;
	(void)y;
	/* a finger scrolls the dashboard; a widget's menu moves it */
	if (!gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(view->edit)) || w == NULL ||
	    lattice_gtk_gesture_is_touch(GTK_GESTURE(source)))
		return NULL;
	return gdk_content_provider_new_typed(G_TYPE_STRING, lattice_widget_instance_get_id(w));
}

static gboolean
on_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkDashboard *view = user_data;
	guint columns = view->board != NULL ? lattice_dashboard_board_get_columns(view->board) : 1;
	gint width = gtk_widget_get_width(view->grid);
	guint column;
	guint row;

	(void)target;
	/* one column says nothing about the columns of the board */
	if (!G_VALUE_HOLDS_STRING(value) || width <= 0 || view->board == NULL || view->narrow)
		return FALSE;
	column = (guint)CLAMP(x / ((gdouble)width / columns), 0, columns - 1);
	row = (guint)MAX(y / (ROW_HEIGHT + GAP), 0);
	lattice_dashboard_board_move(view->board, g_value_get_string(value), column, row);
	return TRUE;
}

/* ── the bar's actions ───────────────────────────────────────────────── */

static void
on_add(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkDashboard *view = user_data;

	(void)button;
	lattice_gtk_widget_add_show(view->backend, NULL);
}

typedef struct
{
	LatticeGtkDashboard *view;
	GtkWidget           *entry;
	gboolean             rename;
} NameAsk;

static void
on_name_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	NameAsk *ask = user_data;
	const gchar *name = gtk_editable_get_text(GTK_EDITABLE(ask->entry));
	g_autoptr(GError) error = NULL;

	(void)dialog;
	if (g_strcmp0(response, "ok") == 0)
	{
		if (ask->rename)
		{
			if (!lattice_dashboard_board_rename(ask->view->board, name, &error))
				lattice_gtk_toast(ask->view->backend, error->message);
		}
		else
		{
			LatticeDashboardBoard *board = lattice_dashboard_add_board(ask->view->dashboard, name, &error);

			if (board == NULL)
				lattice_gtk_toast(ask->view->backend, error->message);
			else
				lattice_dashboard_set_active(ask->view->dashboard, lattice_dashboard_board_get_id(board));
		}
	}
	g_free(ask);
}

/* asks for a dashboard name (a new dashboard, or the current one's) */
static void
ask_name(
	LatticeGtkDashboard *view,
	gboolean             rename
){
	AdwDialog *dialog = adw_alert_dialog_new(rename ? "Rename this dashboard" : "New dashboard", NULL);
	NameAsk *ask = g_new0(NameAsk, 1);

	ask->view = view;
	ask->rename = rename;
	ask->entry = gtk_entry_new();
	gtk_entry_set_activates_default(GTK_ENTRY(ask->entry), TRUE);
	gtk_editable_set_text(GTK_EDITABLE(ask->entry), rename ? lattice_dashboard_board_get_name(view->board) : "");
	gtk_accessible_update_property(GTK_ACCESSIBLE(ask->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, "Name", -1);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), ask->entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "ok",
	                               rename ? "Rename" : "Create", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "ok", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "ok");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect(dialog, "response", G_CALLBACK(on_name_response), ask);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_confirm_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkDashboard *view = user_data;
	const gchar *what = g_object_get_data(G_OBJECT(dialog), "lattice-what");
	g_autoptr(GError) error = NULL;

	if (g_strcmp0(response, "ok") != 0)
		return;
	if (g_strcmp0(what, "reset") == 0)
		lattice_dashboard_reset(view->dashboard);
	else if (!lattice_dashboard_remove_board(view->dashboard, lattice_dashboard_board_get_id(view->board), &error))
		lattice_gtk_toast(view->backend, error->message);
}

static void
confirm(
	LatticeGtkDashboard *view,
	const gchar         *what,
	const gchar         *heading,
	const gchar         *body,
	const gchar         *ok
){
	AdwDialog *dialog = adw_alert_dialog_new(heading, body);

	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "ok", ok, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "ok", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-what", g_strdup(what), g_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_confirm_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static void
on_menu_action(
	GSimpleAction *simple,
	GVariant      *parameter,
	gpointer       user_data
){
	LatticeGtkDashboard *view = user_data;
	const gchar *name = g_action_get_name(G_ACTION(simple));

	if (strcmp(name, "new") == 0)
		ask_name(view, FALSE);
	else if (strcmp(name, "rename") == 0)
		ask_name(view, TRUE);
	else if (strcmp(name, "columns") == 0 && parameter != NULL)
		lattice_dashboard_board_set_columns(view->board, (guint)g_variant_get_int32(parameter));
	else if (strcmp(name, "reset") == 0)
		confirm(view, "reset", "Go back to the default dashboard?",
		        "Every dashboard and sidebar widget is replaced by lattice's defaults, on every device.", "Reset");
	else if (strcmp(name, "remove") == 0)
		confirm(view, "remove", "Remove this dashboard?", "Its widgets go with it.", "Remove");
}

static GtkWidget *
menu_button(
	LatticeGtkDashboard *view
){
	static const gchar * const names[] = { "new", "rename", "reset", "remove", NULL };
	g_autoptr(GSimpleActionGroup) group = g_simple_action_group_new();
	g_autoptr(GSimpleAction) columns = g_simple_action_new("columns", G_VARIANT_TYPE_INT32);
	g_autoptr(GMenu) menu = g_menu_new();
	g_autoptr(GMenu) cols = g_menu_new();
	GtkWidget *button = gtk_menu_button_new();
	guint i;

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(GSimpleAction) action = g_simple_action_new(names[i], NULL);

		g_signal_connect(action, "activate", G_CALLBACK(on_menu_action), view);
		g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(action));
	}
	g_signal_connect(columns, "activate", G_CALLBACK(on_menu_action), view);
	g_action_map_add_action(G_ACTION_MAP(group), G_ACTION(columns));
	g_menu_append(menu, "New dashboard\xe2\x80\xa6", "dashboard.new");
	g_menu_append(menu, "Rename\xe2\x80\xa6", "dashboard.rename");
	for (i = 2; i <= 6; i++)
	{
		g_autofree gchar *label = g_strdup_printf("%u columns", i);
		g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);

		g_menu_item_set_action_and_target_value(item, "dashboard.columns", g_variant_new_int32((gint32)i));
		g_menu_append_item(cols, item);
	}
	g_menu_append_submenu(menu, "Columns", G_MENU_MODEL(cols));
	g_menu_append(menu, "Reset to the default", "dashboard.reset");
	g_menu_append(menu, "Remove this dashboard", "dashboard.remove");
	gtk_widget_insert_action_group(view->root, "dashboard", G_ACTION_GROUP(group));
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "open-menu-symbolic");
	gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(button), G_MENU_MODEL(menu));
	gtk_widget_set_tooltip_text(button, "Dashboard menu");
	return button;
}

/*
 * lattice_gtk_dashboard_new:
 *
 * The dashboard page (made once per window; it moves to the pane that
 * shows it with lattice_gtk_dashboard_attach()).
 */
void
lattice_gtk_dashboard_new(
	LatticeGtkBackend *self
){
	LatticeGtkDashboard *view = g_new0(LatticeGtkDashboard, 1);
	GtkWidget *box;
	GtkWidget *bar;
	GtkWidget *add;
	GtkWidget *scroller;
	GtkWidget *clamp;
	GtkWidget *empty;
	GtkWidget *empty_add;
	GtkDropTarget *drop;

	view->backend = self;
	view->dashboard = lattice_app_get_dashboard(self->app);
	view->cards = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_object_unref);
	self->dashboard = view;

	view->root = adw_breakpoint_bin_new();
	g_object_ref_sink(view->root);
	/* a breakpoint bin has no smallest size of its own */
	gtk_widget_set_size_request(view->root, 280, 150);
	view->tight_at = adw_breakpoint_new(adw_breakpoint_condition_parse("max-width: 1px"));
	g_signal_connect(view->tight_at, "apply", G_CALLBACK(on_tight), view);
	g_signal_connect(view->tight_at, "unapply", G_CALLBACK(on_wide), view);
	adw_breakpoint_bin_add_breakpoint(ADW_BREAKPOINT_BIN(view->root), view->tight_at);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	adw_breakpoint_bin_set_child(ADW_BREAKPOINT_BIN(view->root), box);
	gtk_widget_add_css_class(view->root, "lattice-dashboard");
	gtk_accessible_update_property(GTK_ACCESSIBLE(view->root), GTK_ACCESSIBLE_PROPERTY_LABEL, "Dashboard", -1);

	/* the bar */
	bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_start(bar, GAP);
	gtk_widget_set_margin_end(bar, GAP);
	gtk_widget_set_margin_top(bar, GAP);
	view->names = gtk_string_list_new(NULL);
	view->boards = gtk_drop_down_new(G_LIST_MODEL(view->names), NULL);
	gtk_widget_set_tooltip_text(view->boards, "Dashboards");
	g_signal_connect(view->boards, "notify::selected", G_CALLBACK(on_board_selected), view);
	gtk_box_append(GTK_BOX(bar), view->boards);
	gtk_box_append(GTK_BOX(bar), g_object_new(GTK_TYPE_BOX, "hexpand", TRUE, NULL));
	add = gtk_button_new_from_icon_name("list-add-symbolic");
	gtk_widget_set_tooltip_text(add, "Add widget");
	g_signal_connect(add, "clicked", G_CALLBACK(on_add), view);
	gtk_box_append(GTK_BOX(bar), add);
	view->edit = gtk_toggle_button_new();
	gtk_button_set_icon_name(GTK_BUTTON(view->edit), "document-edit-symbolic");
	gtk_widget_set_tooltip_text(view->edit, lattice_gtk_is_touch() ? "Arrange: each widget's menu moves it"
	                                                              : "Arrange: drag widgets to move them");
	gtk_box_append(GTK_BOX(bar), view->edit);
	gtk_box_append(GTK_BOX(bar), menu_button(view));
	gtk_box_append(GTK_BOX(box), bar);

	/* the grid */
	view->grid = gtk_grid_new();
	gtk_grid_set_column_homogeneous(GTK_GRID(view->grid), TRUE);
	gtk_grid_set_row_spacing(GTK_GRID(view->grid), GAP);
	gtk_grid_set_column_spacing(GTK_GRID(view->grid), GAP);
	gtk_widget_set_margin_start(view->grid, GAP);
	gtk_widget_set_margin_end(view->grid, GAP);
	gtk_widget_set_margin_bottom(view->grid, GAP);
	gtk_widget_set_valign(view->grid, GTK_ALIGN_START);
	drop = gtk_drop_target_new(G_TYPE_STRING, GDK_ACTION_MOVE);
	g_signal_connect(drop, "drop", G_CALLBACK(on_drop), view);
	gtk_widget_add_controller(view->grid, GTK_EVENT_CONTROLLER(drop));
	clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 1400);
	adw_clamp_set_child(ADW_CLAMP(clamp), view->grid);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);

	empty = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty), "view-grid-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(empty), "This dashboard is empty");
	adw_status_page_set_description(ADW_STATUS_PAGE(empty),
	                                "Add widgets: queries and charts, unread rooms, forge issues, feeds, and more.");
	empty_add = gtk_button_new_with_label("Add widget");
	gtk_widget_add_css_class(empty_add, "pill");
	gtk_widget_add_css_class(empty_add, "suggested-action");
	gtk_widget_set_halign(empty_add, GTK_ALIGN_CENTER);
	g_signal_connect(empty_add, "clicked", G_CALLBACK(on_add), view);
	adw_status_page_set_child(ADW_STATUS_PAGE(empty), empty_add);

	view->stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(view->stack), scroller, "grid");
	gtk_stack_add_named(GTK_STACK(view->stack), empty, "empty");
	gtk_widget_set_vexpand(view->stack, TRUE);
	gtk_box_append(GTK_BOX(box), view->stack);

	view->dashboard_changed_id = g_signal_connect(view->dashboard, "changed", G_CALLBACK(on_dashboard_changed), view);
	bind_board(view);
}

/*
 * lattice_gtk_dashboard_attach:
 *
 * Puts the dashboard in @bin (a pane's home page), taking it from where
 * it was.
 */
void
lattice_gtk_dashboard_attach(
	LatticeGtkBackend *self,
	GtkWidget         *bin
){
	LatticeGtkDashboard *view = self->dashboard;
	GtkWidget *parent;

	if (view == NULL || bin == NULL)
		return;
	parent = gtk_widget_get_parent(view->root);
	if (parent == bin)
		return;
	if (parent != NULL && ADW_IS_BIN(parent))
		adw_bin_set_child(ADW_BIN(parent), NULL);
	adw_bin_set_child(ADW_BIN(bin), view->root);
}

/* Lets go of the dashboard (the window closes). */
void
lattice_gtk_dashboard_free(
	LatticeGtkBackend *self
){
	LatticeGtkDashboard *view = self->dashboard;

	if (view == NULL)
		return;
	self->dashboard = NULL;
	g_clear_signal_handler(&view->dashboard_changed_id, view->dashboard);
	g_signal_handlers_disconnect_by_data(view->dashboard, view);
	if (view->board != NULL)
		g_clear_signal_handler(&view->board_changed_id, view->board);
	g_clear_object(&view->board);
	g_hash_table_unref(view->cards);
	g_clear_object(&view->root);
	g_free(view->cursor);
	g_free(view);
}

/* whether the dashboard is what the window shows now */
static gboolean
showing(
	LatticeGtkBackend *self
){
	return self->dashboard != NULL && gtk_widget_get_mapped(self->dashboard->root);
}

/*
 * lattice_gtk_dashboard_key:
 *
 * The normal state's keys while the dashboard shows: "down", "up",
 * "left", "right", "first", "last", "settings", "refresh", "remove"
 * (the second d), "add".  Returns %FALSE when the dashboard is not on
 * screen (the keys act on the conversation then).
 */
gboolean
lattice_gtk_dashboard_key(
	LatticeGtkBackend *self,
	const gchar       *how
){
	LatticeGtkDashboard *view = self->dashboard;
	LatticeWidgetInstance *at;
	LatticeWidgetInstance *next = NULL;

	if (!showing(self) || view->board == NULL)
		return FALSE;
	at = view->cursor != NULL ? lattice_dashboard_board_lookup(view->board, view->cursor) : NULL;
	if (strcmp(how, "add") == 0)
	{
		lattice_gtk_widget_add_show(self, NULL);
		return TRUE;
	}
	if (strcmp(how, "down") == 0 || strcmp(how, "up") == 0 || strcmp(how, "left") == 0 ||
	    strcmp(how, "right") == 0 || at == NULL)
	{
		gint dx = strcmp(how, "left") == 0 ? -1 : strcmp(how, "right") == 0 ? 1 : 0;
		gint dy = strcmp(how, "up") == 0 ? -1 : strcmp(how, "down") == 0 ? 1 : 0;

		next = lattice_dashboard_board_find_neighbour(view->board, view->cursor, dx, dy);
		if (next != NULL)
			set_cursor(view, lattice_widget_instance_get_id(next));
		return TRUE;
	}
	if (strcmp(how, "first") == 0 || strcmp(how, "last") == 0)
	{
		GListModel *widgets = lattice_dashboard_board_get_widgets(view->board);
		guint n = g_list_model_get_n_items(widgets);
		guint best_row = 0;
		guint i;

		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);
			guint r;
			guint c;

			lattice_widget_instance_get_geometry(w, &c, &r, NULL, NULL);
			if (next == NULL || (strcmp(how, "first") == 0 ? (r * 100 + c) < best_row : (r * 100 + c) > best_row))
			{
				next = w;
				best_row = r * 100 + c;
			}
		}
		if (next != NULL)
			set_cursor(view, lattice_widget_instance_get_id(next));
		return TRUE;
	}
	if (strcmp(how, "settings") == 0)
		lattice_gtk_widget_settings_show(self, at);
	else if (strcmp(how, "refresh") == 0)
		lattice_widget_instance_refresh(at);
	else if (strcmp(how, "remove") == 0)
	{
		g_autofree gchar *id = g_strdup(lattice_widget_instance_get_id(at));

		lattice_dashboard_board_remove(view->board, id);
		lattice_minibuffer_message(self->minibuffer, "Removed the widget");
	}
	return TRUE;
}

/*
 * lattice_gtk_dashboard_refresh_all:
 *
 * Every widget of the dashboard drawn again now.
 */
void
lattice_gtk_dashboard_refresh_all(
	LatticeGtkBackend *self
){
	GListModel *widgets;
	guint n;
	guint i;

	if (self->dashboard == NULL || self->dashboard->board == NULL)
		return;
	widgets = lattice_dashboard_board_get_widgets(self->dashboard->board);
	n = g_list_model_get_n_items(widgets);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

		lattice_widget_instance_refresh(w);
	}
}

/*
 * lattice_gtk_dashboard_toggle_edit:
 *
 * Arranging on or off (dragging cards moves them).
 */
void
lattice_gtk_dashboard_toggle_edit(
	LatticeGtkBackend *self
){
	if (self->dashboard != NULL)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(self->dashboard->edit),
		                             !gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(self->dashboard->edit)));
}

/*
 * lattice_gtk_dashboard_next:
 *
 * The next dashboard (wrapping), for the dashboard-next command.
 */
void
lattice_gtk_dashboard_next(
	LatticeGtkBackend *self
){
	GListModel *boards;
	guint n;
	guint i;

	if (self->dashboard == NULL)
		return;
	boards = lattice_dashboard_get_boards(self->dashboard->dashboard);
	n = g_list_model_get_n_items(boards);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeDashboardBoard) board = g_list_model_get_item(boards, i);

		if (board == self->dashboard->board)
		{
			g_autoptr(LatticeDashboardBoard) next = g_list_model_get_item(boards, (i + 1) % n);

			lattice_dashboard_set_active(self->dashboard->dashboard, lattice_dashboard_board_get_id(next));
			return;
		}
	}
}
