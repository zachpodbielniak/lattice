/* lattice-web-widgets.c - widgets, the dashboard and room info in the browser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every LatticeWidgetData kind as HTML: text, a stat, lists (plain,
 * key/value, links), a table, a chart (the library's SVG,
 * lattice_widget_data_render_svg(): numbers and fixed class names in its
 * attributes, escaped character data for labels), progress, empty and
 * error.  Untrusted strings (titles, cells, labels, a plugin's or a
 * room's data) reach the page only as text htmx-glib escapes.
 *
 * Pages: /dashboard (the boards of LatticeDashboard: switch, add a board,
 * add, move and remove widgets) and /room/info (LatticeRoomSidebar: the
 * room's facts, its entries as links to the panes that do them, and its
 * widgets).  A widget refreshes only while a page shows it
 * (lattice_widget_instance_set_visible()); its "changed" pushes a
 * "widgets" event and the page re-fetches.  Closing the last page stops
 * them (lattice_web_widgets_hide()).
 *
 * A widget's row action is looked up again on the server from the
 * instance's own data, by position: the browser never names an action.
 * Rooms and messages open in the chat pane; a link is shown in full and
 * opens only on the user's click; a command runs through a headless
 * LatticeCommands, which runs prompt-free commands only (the rest answer
 * "open this in GTK or the terminal"); a plugin action goes to its
 * provider.
 */

#include "lattice-web-private.h"

#include <string.h>

#define dress lattice_web_dress
#define adopt lattice_web_adopt
#define span lattice_web_span
#define finish lattice_web_finish

/* ── which widgets are shown ─────────────────────────────────────────── */

static void
on_widget_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)widget;
	self->widgets_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/*
 * lattice_web_widgets_hide:
 *
 * No page shows widgets any more: every one shown stops refreshing
 * (lattice_widget_instance_set_visible (FALSE)) and is let go.
 */
void
lattice_web_widgets_hide(
	LatticeWebBackend *self
){
	guint i;

	for (i = 0; self->shown != NULL && i < self->shown->len; i++)
	{
		LatticeWidgetInstance *w = g_ptr_array_index(self->shown, i);

		g_signal_handlers_disconnect_by_data(w, self);
		lattice_widget_instance_set_visible(w, FALSE);
	}
	if (self->shown != NULL)
		g_ptr_array_set_size(self->shown, 0);
	if (self->sidebar != NULL)
		g_signal_handlers_disconnect_by_data(self->sidebar, self);
	g_clear_object(&self->sidebar);
}

/* @widgets (a list of LatticeWidgetInstance) become the shown ones. */
static void
show_widgets(
	LatticeWebBackend *self,
	GListModel        *widgets
){
	g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	/* the new ones first, so a widget on both stays visible throughout */
	for (i = 0; widgets != NULL && i < g_list_model_get_n_items(widgets); i++)
	{
		LatticeWidgetInstance *w = g_list_model_get_item(widgets, i);

		lattice_widget_instance_set_visible(w, TRUE);
		g_ptr_array_add(next, w);
	}
	for (i = 0; self->shown != NULL && i < self->shown->len; i++)
	{
		LatticeWidgetInstance *w = g_ptr_array_index(self->shown, i);
		guint at;

		g_signal_handlers_disconnect_by_data(w, self);
		if (!g_ptr_array_find(next, w, &at))
			lattice_widget_instance_set_visible(w, FALSE);
	}
	if (self->shown == NULL)
		self->shown = g_ptr_array_new_with_free_func(g_object_unref);
	g_ptr_array_set_size(self->shown, 0);
	for (i = 0; i < next->len; i++)
	{
		LatticeWidgetInstance *w = g_ptr_array_index(next, i);

		g_signal_connect(w, "changed", G_CALLBACK(on_widget_changed), self);
		g_ptr_array_add(self->shown, g_object_ref(w));
	}
}

/* ── one widget's data ───────────────────────────────────────────────── */

/*
 * activate_button:
 *
 * The button that carries out the action at @index (@what: "item" or
 * "row") of the widget @widget_id in @scope_key (board or room)
 * @scope.  It posts positions only; the server finds the action again.
 */
static HtmxButton *
activate_button(
	LatticeWidgetAction *action,
	const gchar         *scope_key,
	const gchar         *scope,
	const gchar         *widget_id,
	const gchar         *what,
	guint                index,
	const gchar         *label
){
	g_autofree gchar *at = g_strdup_printf("%u", index);
	g_autofree gchar *vals = lattice_web_vals("scope", scope_key, "id", scope, "widget", widget_id, "what", what,
	                                          "key", at, NULL);
	g_autofree gchar *describe = lattice_widget_action_describe(action);

	return lattice_web_action_button(label, "act widget-act", "/widget/activate", vals, "#chat", describe);
}

/* "3 h ago" for an item's time, or NULL when it has none. */
static gchar *
item_time(
	LatticeWidgetItem *item
){
	gint64 at = lattice_widget_item_get_time(item);

	if (at <= 0)
		return NULL;
	return lattice_text_relative_label(at, g_get_real_time() / G_USEC_PER_SEC);
}

/* The list kinds: list, key/value, links. */
static HtmxNode *
render_items(
	LatticeWidgetData *data,
	const gchar       *scope_key,
	const gchar       *scope,
	const gchar       *widget_id
){
	LatticeWidgetDataKind kind = lattice_widget_data_get_kind(data);
	HtmxUl *list = htmx_ul_new();
	guint n = lattice_widget_data_get_n_items(data);
	guint i;

	dress(list, kind == LATTICE_WIDGET_DATA_KEY_VALUE ? "widget-list key-value"
	            : kind == LATTICE_WIDGET_DATA_LINKS ? "widget-list links" : "widget-list", NULL);
	for (i = 0; i < n; i++)
	{
		LatticeWidgetItem *item = lattice_widget_data_get_item(data, i);
		LatticeWidgetAction *action = lattice_widget_item_get_action(item);
		g_autofree gchar *when = item_time(item);
		HtmxLi *li = htmx_li_new();
		const gchar *v;

		/* the item's icon is a desktop icon name: the browser has no such icons */
		adopt(li, span("item-title", lattice_widget_item_get_title(item)));
		if ((v = lattice_widget_item_get_value(item)) != NULL)
			adopt(li, span("item-value", v));
		if ((v = lattice_widget_item_get_badge(item)) != NULL)
			adopt(li, span("badge", v));
		if ((v = lattice_widget_item_get_subtitle(item)) != NULL)
			adopt(li, span("item-subtitle dim", v));
		if (when != NULL)
			adopt(li, span("item-time dim", when));
		if (action != NULL && widget_id != NULL)
			adopt(li, activate_button(action, scope_key, scope, widget_id, "item", i,
			                          lattice_widget_action_get_kind(action) == LATTICE_WIDGET_ACTION_OPEN_URI
			                          ? "Open link\xe2\x80\xa6" : "Open"));
		adopt(list, li);
	}
	if (n == 0)
		adopt(list, dress(htmx_li_new(), "empty", "Nothing here"));
	return HTMX_NODE(list);
}

/* A table: the columns, then the rows, each with its action. */
static HtmxNode *
render_table(
	LatticeWidgetData *data,
	const gchar       *scope_key,
	const gchar       *scope,
	const gchar       *widget_id
){
	HtmxDiv *wrap = htmx_div_new();
	guint columns = lattice_widget_data_get_n_columns(data);
	guint rows = lattice_widget_data_get_n_rows(data);
	gboolean any_action = FALSE;
	guint r;
	guint c;

	/* typed elements: every cell is escaped text */
	dress(wrap, "widget-table-wrap", NULL);
	for (r = 0; r < rows && !any_action; r++)
		any_action = lattice_widget_data_get_row_action(data, r) != NULL;
	{
		HtmxElement *table = HTMX_ELEMENT(htmx_table_new());
		HtmxElement *head = HTMX_ELEMENT(htmx_thead_new());
		HtmxElement *body = HTMX_ELEMENT(htmx_tbody_new());
		HtmxElement *tr = HTMX_ELEMENT(htmx_tr_new());

		dress(table, "widget-table", NULL);
		for (c = 0; c < columns; c++)
			adopt(tr, dress(htmx_th_new(), NULL, lattice_widget_data_get_column(data, c)));
		if (any_action && widget_id != NULL)
			adopt(tr, dress(htmx_th_new(), "sr-only", "Action"));
		adopt(head, tr);
		adopt(table, head);
		for (r = 0; r < rows; r++)
		{
			LatticeWidgetAction *action = lattice_widget_data_get_row_action(data, r);

			tr = HTMX_ELEMENT(htmx_tr_new());
			for (c = 0; c < columns; c++)
			{
				const gchar *cell = lattice_widget_data_get_cell(data, r, c);

				adopt(tr, dress(htmx_td_new(), NULL, cell != NULL ? cell : ""));
			}
			if (any_action && widget_id != NULL)
			{
				HtmxElement *td = HTMX_ELEMENT(htmx_td_new());

				if (action != NULL)
					adopt(td, activate_button(action, scope_key, scope, widget_id, "row", r, "Open"));
				adopt(tr, td);
			}
			adopt(body, tr);
		}
		adopt(table, body);
		adopt(wrap, table);
	}
	return HTMX_NODE(wrap);
}

/*
 * lattice_web_render_widget:
 * @self: the backend
 * @data: what a widget shows
 * @scope_key: (nullable): "board" or "room": where the widget lives
 * @scope: (nullable): the board's or the room's id
 * @widget_id: (nullable): the widget's id (%NULL: no action buttons)
 *
 * @data as HTML, by kind.  A chart is the library's SVG
 * (lattice_widget_data_render_svg(), inserted as markup: numbers and
 * fixed class names only, its labels escaped) with a legend of escaped
 * series names; everything else is typed elements with escaped text.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_widget(
	LatticeWebBackend *self,
	LatticeWidgetData *data,
	const gchar       *scope_key,
	const gchar       *scope,
	const gchar       *widget_id
){
	HtmxDiv *box = htmx_div_new();
	const gchar *footer;

	(void)self;
	dress(box, "widget-data", NULL);
	if (data == NULL)
	{
		adopt(box, dress(htmx_p_new(), "dim", "Loading\xe2\x80\xa6"));
		return finish(box);
	}
	switch (lattice_widget_data_get_kind(data))
	{
	case LATTICE_WIDGET_DATA_TEXT:
		adopt(box, dress(htmx_p_new(), "widget-text", lattice_widget_data_get_text(data)));
		break;
	case LATTICE_WIDGET_DATA_STAT:
	{
		gint trend = lattice_widget_data_get_stat_trend(data);
		const gchar *delta = lattice_widget_data_get_stat_delta(data);
		HtmxP *p = htmx_p_new();

		dress(p, "widget-stat", NULL);
		adopt(p, span("stat-value", lattice_widget_data_get_text(data)));
		if (delta != NULL)
		{
			g_autofree gchar *line = g_strdup_printf("%s%s", delta, trend > 0 ? " \xe2\x96\xb2"
			                                                        : trend < 0 ? " \xe2\x96\xbc" : "");

			adopt(p, span(trend > 0 ? "stat-delta up" : trend < 0 ? "stat-delta down" : "stat-delta", line));
		}
		adopt(box, p);
		if (lattice_widget_data_get_stat_label(data) != NULL)
			adopt(box, dress(htmx_p_new(), "stat-label dim", lattice_widget_data_get_stat_label(data)));
		break;
	}
	case LATTICE_WIDGET_DATA_LIST:
	case LATTICE_WIDGET_DATA_KEY_VALUE:
	case LATTICE_WIDGET_DATA_LINKS:
		adopt(box, render_items(data, scope_key, scope, widget_id));
		break;
	case LATTICE_WIDGET_DATA_TABLE:
		adopt(box, render_table(data, scope_key, scope, widget_id));
		break;
	case LATTICE_WIDGET_DATA_CHART:
	{
		g_autofree gchar *svg = lattice_widget_data_render_svg(data, LATTICE_WEB_CHART_WIDTH,
		                                                       LATTICE_WEB_CHART_HEIGHT);
		HtmxDiv *holder = htmx_div_new();
		HtmxUl *legend = htmx_ul_new();
		guint s;

		/* the library's markup: numbers, fixed classes, escaped labels */
		dress(holder, "chart-holder", NULL);
		htmx_node_set_html_content(HTMX_NODE(holder), svg != NULL ? svg : "");
		adopt(box, holder);
		dress(legend, "chart-legend", NULL);
		for (s = 0; s < MIN(lattice_widget_data_get_n_series(data), LATTICE_WIDGET_DATA_MAX_SERIES); s++)
		{
			g_autofree gchar *swatch = g_strdup_printf("swatch series-%u", s);
			HtmxLi *li = htmx_li_new();
			const gchar *name = lattice_widget_data_get_series_name(data, s);

			adopt(li, span(swatch, "\xe2\x96\xa0"));
			adopt(li, span(NULL, name != NULL && *name != '\0' ? name : "values"));
			adopt(legend, li);
		}
		adopt(box, legend);
		break;
	}
	case LATTICE_WIDGET_DATA_PROGRESS:
	{
		gdouble fraction = lattice_widget_data_get_fraction(data);
		HtmxProgress *bar = htmx_progress_new_with_value((gint)(CLAMP(fraction, 0.0, 1.0) * 100.0 + 0.5), 100);
		const gchar *label = lattice_widget_data_get_text(data);

		dress(bar, "widget-progress", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(bar), "aria-label", label != NULL ? label : "progress");
		adopt(box, bar);
		if (label != NULL && *label != '\0')
			adopt(box, dress(htmx_p_new(), "dim", label));
		break;
	}
	case LATTICE_WIDGET_DATA_EMPTY:
		adopt(box, dress(htmx_p_new(), "placeholder", lattice_widget_data_get_text(data)));
		break;
	case LATTICE_WIDGET_DATA_ERROR:
	default:
		adopt(box, dress(htmx_p_new(), "error", lattice_widget_data_get_text(data)));
		break;
	}
	footer = lattice_widget_data_get_footer(data);
	if (footer != NULL && *footer != '\0')
		adopt(box, dress(htmx_p_new(), "widget-footer dim", footer));
	return finish(box);
}

/* "Loading…", "Out of date", the error: what the widget's state says. */
static const gchar *
state_label(
	LatticeWidgetInstance *w
){
	switch (lattice_widget_instance_get_state(w))
	{
	case LATTICE_WIDGET_STATE_LOADING: return "Loading\xe2\x80\xa6";
	case LATTICE_WIDGET_STATE_STALE: return "Out of date";
	case LATTICE_WIDGET_STATE_UNAVAILABLE: return "Not available";
	case LATTICE_WIDGET_STATE_ERROR: return lattice_widget_instance_get_error(w);
	case LATTICE_WIDGET_STATE_IDLE:
	case LATTICE_WIDGET_STATE_READY:
	default: return NULL;
	}
}

/* A small button that posts @vals to @action, refreshing @target. */
static HtmxButton *
tool_button(
	const gchar *label,
	const gchar *title,
	const gchar *action,
	const gchar *vals,
	const gchar *target
){
	HtmxButton *b = lattice_web_action_button(label, "act tool", action, vals, target, title);

	htmx_element_set_attribute(HTMX_ELEMENT(b), "aria-label", title);
	return b;
}

/*
 * widget_card:
 *
 * One placed widget: its title, its state, its data, and (on a
 * dashboard) Move and Remove; in a room, Remove and Add to dashboard.
 */
static HtmxSection *
widget_card(
	LatticeWebBackend     *self,
	LatticeWidgetInstance *w,
	const gchar           *scope_key,
	const gchar           *scope
){
	HtmxSection *card = htmx_section_new();
	HtmxHeader *head = htmx_header_new();
	HtmxDiv *tools = htmx_div_new();
	const gchar *id = lattice_widget_instance_get_id(w);
	const gchar *state = state_label(w);
	gboolean board = g_strcmp0(scope_key, "board") == 0;
	g_autofree gchar *classes = NULL;
	g_autofree gchar *data = NULL;
	guint col;
	guint row;
	guint width;
	guint height;

	lattice_widget_instance_get_geometry(w, &col, &row, &width, &height);
	classes = g_strdup_printf("card widget span-%u tall-%u", CLAMP(width, 1, 12), CLAMP(height, 1, 6));
	dress(card, classes, NULL);
	dress(head, "widget-head", NULL);
	adopt(head, dress(htmx_h3_new(), NULL, lattice_widget_instance_get_title(w)));
	if (state != NULL)
		adopt(head, span(lattice_widget_instance_get_state(w) == LATTICE_WIDGET_STATE_ERROR ? "error" : "dim",
		                 state));
	dress(tools, "widget-tools", NULL);
	if (board)
	{
		static const struct { const gchar *label; const gchar *title; const gchar *dx; const gchar *dy; } moves[] = {
			{ "\xe2\x86\x90", "Move left", "-1", "0" }, { "\xe2\x86\x92", "Move right", "1", "0" },
			{ "\xe2\x86\x91", "Move up", "0", "-1" }, { "\xe2\x86\x93", "Move down", "0", "1" } };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(moves); i++)
		{
			g_autofree gchar *vals = lattice_web_vals("board", scope, "widget", id, "dx", moves[i].dx, "dy",
			                                          moves[i].dy, NULL);

			adopt(tools, tool_button(moves[i].label, moves[i].title, "/dashboard/move", vals, "#dashboard"));
		}
		{
			g_autofree gchar *vals = lattice_web_vals("board", scope, "widget", id, NULL);
			HtmxButton *rm = tool_button("\xe2\x9c\x95", "Remove this widget", "/dashboard/remove", vals, "#dashboard");

			htmx_element_set_attribute(HTMX_ELEMENT(rm), "hx-confirm", "Remove this widget from the dashboard?");
			adopt(tools, rm);
		}
	}
	else
	{
		g_autofree gchar *vals = lattice_web_vals("room", scope, "widget", id, NULL);
		HtmxButton *rm = tool_button("\xe2\x9c\x95", "Remove this widget", "/room/info/remove", vals, "#room-info");

		adopt(tools, tool_button("\xf0\x9f\x93\x8c", "Add to the dashboard", "/room/info/pin", vals, "#room-info"));
		htmx_element_set_attribute(HTMX_ELEMENT(rm), "hx-confirm", "Remove this widget?");
		adopt(tools, rm);
	}
	adopt(head, tools);
	adopt(card, head);
	data = lattice_web_render_widget(self, lattice_widget_instance_get_data(w), scope_key, scope, id);
	{
		HtmxDiv *holder = htmx_div_new();

		/* rendered above from typed elements and the library's SVG */
		htmx_node_set_html_content(HTMX_NODE(holder), data);
		dress(holder, "widget-body", NULL);
		adopt(card, holder);
	}
	return card;
}

/* The "Add a widget" form for @context, posting @action with @hidden_key=@hidden. */
static HtmxForm *
add_form(
	LatticeWebBackend   *self,
	LatticeWidgetContext context,
	const gchar         *action,
	const gchar         *target,
	const gchar         *hidden_key,
	const gchar         *hidden
){
	g_autoptr(GPtrArray) types = lattice_widget_registry_list_types(lattice_app_get_widget_registry(self->app),
	                                                                 context);
	HtmxForm *form = htmx_form_new();
	HtmxSelect *select = htmx_select_new_with_name("type");
	HtmxLabel *wrap = htmx_label_new();
	HtmxButton *go = htmx_button_new_with_label("Add widget");
	guint i;

	dress(form, "setting add-widget", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", target);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	adopt(form, htmx_input_new_hidden(hidden_key, hidden));
	for (i = 0; types != NULL && i < types->len; i++)
	{
		LatticeWidgetType *t = g_ptr_array_index(types, i);

		adopt(select, htmx_option_new_with_value(lattice_widget_type_get_id(t), lattice_widget_type_get_name(t)));
	}
	adopt(wrap, span("field-label", "Add a widget"));
	adopt(wrap, select);
	adopt(form, wrap);
	if (context == LATTICE_WIDGET_CONTEXT_ROOM)
	{
		HtmxLabel *every = htmx_label_new();
		HtmxInput *box = htmx_input_new(HTMX_INPUT_CHECKBOX);

		htmx_input_set_name(box, "every");
		htmx_input_set_value(box, "1");
		adopt(every, box);
		adopt(every, span(NULL, " in every room"));
		adopt(form, every);
	}
	htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
	adopt(form, go);
	return form;
}

/* ── the dashboard ───────────────────────────────────────────────────── */

/* widgets ordered as they are placed: by row, then column */
static gint
compare_geometry(
	gconstpointer a,
	gconstpointer b
){
	LatticeWidgetInstance *wa = *(LatticeWidgetInstance * const *)a;
	LatticeWidgetInstance *wb = *(LatticeWidgetInstance * const *)b;
	guint ca;
	guint ra;
	guint cb;
	guint rb;

	lattice_widget_instance_get_geometry(wa, &ca, &ra, NULL, NULL);
	lattice_widget_instance_get_geometry(wb, &cb, &rb, NULL, NULL);
	if (ra != rb)
		return ra < rb ? -1 : 1;
	return ca < cb ? -1 : ca > cb ? 1 : 0;
}

/* The board @board_id names, else the active one. */
static LatticeDashboardBoard *
board_for(
	LatticeWebBackend *self,
	const gchar       *board_id
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);
	LatticeDashboardBoard *board = NULL;

	if (dashboard == NULL)
		return NULL;
	if (board_id != NULL)
		board = lattice_dashboard_lookup_board(dashboard, board_id);
	return board != NULL ? board : lattice_dashboard_get_active(dashboard);
}

/**
 * lattice_web_render_dashboard:
 * @self: the backend
 * @board_id: (nullable): the board to show (%NULL: the active one)
 * @pane: %TRUE for the whole chat pane, %FALSE for #dashboard only
 * @notice: (nullable): a line saying what happened
 *
 * The dashboard: a tab per board (and a form for a new one), the board's
 * widgets in a grid (the library's geometry as span classes, in row then
 * column order), each with Move and Remove, and Add a widget.  The shown
 * widgets refresh; the rest stop.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_dashboard(
	LatticeWebBackend *self,
	const gchar       *board_id,
	gboolean           pane,
	const gchar       *notice
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);
	LatticeDashboardBoard *board = board_for(self, board_id);
	HtmxDiv *part = htmx_div_new();
	const gchar *id = board != NULL ? lattice_dashboard_board_get_id(board) : NULL;
	g_autofree gchar *base = lattice_web_url_with("/dashboard", "board", id != NULL ? id : "");
	g_autofree gchar *refresh = g_strdup_printf("%s&part=1", base);

	htmx_element_set_id(HTMX_ELEMENT(part), "dashboard");
	dress(part, "dashboard", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", refresh);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));
	if (dashboard == NULL || board == NULL)
	{
		lattice_web_widgets_hide(self);
		adopt(part, dress(htmx_p_new(), "placeholder", "Sign in to use the dashboard."));
	}
	else
	{
		GListModel *boards = lattice_dashboard_get_boards(dashboard);
		GListModel *widgets = lattice_dashboard_board_get_widgets(board);
		g_autoptr(GPtrArray) sorted = g_ptr_array_new_with_free_func(g_object_unref);
		HtmxNav *tabs = htmx_nav_new();
		HtmxDiv *grid = htmx_div_new();
		g_autofree gchar *grid_class = g_strdup_printf("widget-grid cols-%u",
		                                               CLAMP(lattice_dashboard_board_get_columns(board), 1,
		                                                     LATTICE_DASHBOARD_MAX_COLUMNS));
		guint i;

		/* the boards */
		dress(tabs, "board-tabs", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(tabs), "aria-label", "Dashboards");
		for (i = 0; i < g_list_model_get_n_items(boards); i++)
		{
			g_autoptr(LatticeDashboardBoard) b = g_list_model_get_item(boards, i);
			g_autofree gchar *url = lattice_web_url_with("/dashboard", "board", lattice_dashboard_board_get_id(b));
			gboolean current = (b == board);
			HtmxA *link = lattice_web_pane_link("/", url, current ? "board-tab current" : "board-tab",
			                                    lattice_dashboard_board_get_name(b));

			if (current)
				htmx_element_set_attribute(HTMX_ELEMENT(link), "aria-current", "page");
			adopt(tabs, link);
		}
		{
			HtmxForm *form = htmx_form_new();
			HtmxInput *name = htmx_input_new(HTMX_INPUT_TEXT);
			HtmxButton *go = htmx_button_new_with_label("New dashboard");

			dress(form, "new-board", NULL);
			htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/dashboard/board");
			htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#chat");
			htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
			htmx_input_set_name(name, "name");
			htmx_element_set_attribute(HTMX_ELEMENT(name), "maxlength", "64");
			htmx_element_set_attribute(HTMX_ELEMENT(name), "placeholder", "Name");
			htmx_element_set_attribute(HTMX_ELEMENT(name), "aria-label", "New dashboard name");
			adopt(form, name);
			htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
			adopt(form, go);
			adopt(tabs, form);
		}
		adopt(part, tabs);

		/* the widgets, shown (and so refreshing) while this page is open */
		show_widgets(self, widgets);
		for (i = 0; i < g_list_model_get_n_items(widgets); i++)
			g_ptr_array_add(sorted, g_list_model_get_item(widgets, i));
		g_ptr_array_sort(sorted, compare_geometry);
		dress(grid, grid_class, NULL);
		for (i = 0; i < sorted->len; i++)
			adopt(grid, widget_card(self, g_ptr_array_index(sorted, i), "board", id));
		if (sorted->len == 0)
			adopt(grid, dress(htmx_p_new(), "placeholder", "No widgets on this dashboard yet: add one below."));
		adopt(part, grid);
		adopt(part, add_form(self, LATTICE_WIDGET_CONTEXT_DASHBOARD, "/dashboard/add", "#dashboard", "board", id));
	}
	if (!pane)
		return finish(part);
	return lattice_web_render_pane(self, "dashboard-page", "Dashboard", NULL, finish(part));
}

/* GET /dashboard[?board=ID][&part=1] */
static HtmxResponse *
handle_dashboard(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *board;
	gboolean part;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	board = lattice_web_valid_id(htmx_request_get_query_param(request, "board"));
	part = g_strcmp0(htmx_request_get_query_param(request, "part"), "1") == 0;
	if (board != NULL && !part && lattice_app_get_dashboard(self->app) != NULL)
		(void)lattice_dashboard_set_active(lattice_app_get_dashboard(self->app), board);
	return lattice_web_html(lattice_web_render_dashboard(self, board, !part, NULL));
}

/*
 * handle_dashboard_change:
 *
 * POST /dashboard/add (board, type), /dashboard/move (board, widget, dx,
 * dy: -1..1), /dashboard/remove (board, widget), /dashboard/board
 * (name): one change, made by LatticeDashboard (which bounds and stores
 * it); the answer is the board again, with what happened.
 */
static HtmxResponse *
handle_dashboard_change(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeDashboard *dashboard;
	LatticeDashboardBoard *board;
	HtmxResponse *gate;
	const gchar *path;
	const gchar *widget_id;
	g_autoptr(GError) error = NULL;
	const gchar *notice = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	dashboard = lattice_app_get_dashboard(self->app);
	if (dashboard == NULL)
		return lattice_web_not_found();
	path = htmx_request_get_path(request);
	if (g_strcmp0(path, "/dashboard/board") == 0)
	{
		const gchar *name = lattice_web_param(request, "name");
		LatticeDashboardBoard *made;

		if (name == NULL || !g_utf8_validate(name, -1, NULL) || strlen(name) > LATTICE_DASHBOARD_NAME_MAX)
			return lattice_web_not_found();
		made = lattice_dashboard_add_board(dashboard, name, &error);
		if (made != NULL)
			(void)lattice_dashboard_set_active(dashboard, lattice_dashboard_board_get_id(made));
		return lattice_web_html(lattice_web_render_dashboard(self, made != NULL ? lattice_dashboard_board_get_id(made)
		                                                                        : NULL, TRUE,
		                                                     error != NULL ? error->message : "Dashboard added."));
	}
	board = lattice_dashboard_lookup_board(dashboard, lattice_web_valid_id(lattice_web_param(request, "board")));
	if (board == NULL)
		return lattice_web_not_found();
	widget_id = lattice_web_valid_id(lattice_web_param(request, "widget"));
	if (g_strcmp0(path, "/dashboard/add") == 0)
	{
		const gchar *type = lattice_web_valid_id(lattice_web_param(request, "type"));

		if (type == NULL)
			return lattice_web_not_found();
		notice = lattice_dashboard_add_widget(dashboard, board, type, NULL, &error) != NULL ? "Widget added." : NULL;
	}
	else if (g_strcmp0(path, "/dashboard/move") == 0)
	{
		LatticeWidgetInstance *w = widget_id != NULL ? lattice_dashboard_board_lookup(board, widget_id) : NULL;
		gint64 dx = 0;
		gint64 dy = 0;
		guint col;
		guint row;

		if (w == NULL || !g_ascii_string_to_signed(lattice_web_param(request, "dx"), 10, -1, 1, &dx, NULL) ||
		    !g_ascii_string_to_signed(lattice_web_param(request, "dy"), 10, -1, 1, &dy, NULL))
			return lattice_web_not_found();
		lattice_widget_instance_get_geometry(w, &col, &row, NULL, NULL);
		if ((dx < 0 && col == 0) || (dy < 0 && row == 0) ||
		    !lattice_dashboard_board_move(board, widget_id, (guint)((gint64)col + dx), (guint)((gint64)row + dy)))
			notice = "It cannot move there.";
	}
	else if (g_strcmp0(path, "/dashboard/remove") == 0)
	{
		if (widget_id == NULL || !lattice_dashboard_board_remove(board, widget_id))
			return lattice_web_not_found();
		notice = "Widget removed.";
	}
	else
		return lattice_web_not_found();
	return lattice_web_html(lattice_web_render_dashboard(self, lattice_dashboard_board_get_id(board), FALSE,
	                                                     error != NULL ? error->message : notice));
}

/* ── room info ───────────────────────────────────────────────────────── */

/*
 * entry_url:
 *
 * The pane a room info entry opens (the browser's own pages), or NULL
 * when that is done in the desktop or terminal app.
 */
static gchar *
entry_url(
	LatticeRoomSidebarEntryKind kind,
	const gchar                *room_id
){
	g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);

	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
		return g_strdup_printf("/room-settings?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		return g_strdup_printf("/threads?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		return g_strdup_printf("/pins?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
		return g_strdup_printf("/query?room=%s&q=has%%3Afile", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		return g_strdup_printf("/query?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
		return g_strdup_printf("/poll/new?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		return g_strdup_printf("/export?room=%s", room);
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
	default:
		return NULL;
	}
}

static void
on_sidebar_changed(
	LatticeRoomSidebar *sidebar,
	gpointer            user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)sidebar;
	self->widgets_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/**
 * lattice_web_render_room_info:
 * @self: the backend
 * @room_id: a room the account holds
 * @pane: %TRUE for the whole chat pane, %FALSE for #room-info only
 * @notice: (nullable): a line saying what happened
 *
 * The room's info (#LatticeRoomSidebar): name, topic, address,
 * encryption, who may join and read; the link to the room (text to
 * copy); the entries, each a link to the pane that does it (or a note
 * that it is done in the desktop or terminal app); the room's widgets,
 * shown while the page is open, with Add, Remove and Add to dashboard.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_room_info(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           pane,
	const gchar       *notice
){
	HtmxDiv *part = htmx_div_new();
	LatticeRoomSidebar *sidebar;
	g_autofree gchar *base = lattice_web_url_with("/room/info", "room", room_id);
	g_autofree gchar *refresh = g_strdup_printf("%s&part=1", base);
	g_autofree gchar *href = lattice_web_url_with("/", "room", room_id);
	GListModel *entries;
	HtmxSection *card;
	HtmxUl *list;
	guint i;

	/* one sidebar object while its page is open: it follows the room */
	if (self->sidebar == NULL || g_strcmp0(lattice_room_sidebar_get_room_id(self->sidebar), room_id) != 0)
	{
		lattice_web_widgets_hide(self);
		self->sidebar = lattice_room_sidebar_new(self->app, room_id);
		g_signal_connect(self->sidebar, "changed", G_CALLBACK(on_sidebar_changed), self);
	}
	sidebar = self->sidebar;

	htmx_element_set_id(HTMX_ELEMENT(part), "room-info");
	dress(part, "room-info", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", refresh);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));

	/* the facts */
	card = htmx_section_new();
	dress(card, "card", NULL);
	adopt(card, dress(htmx_h3_new(), NULL, lattice_room_sidebar_get_name(sidebar)));
	if (lattice_room_sidebar_get_topic(sidebar) != NULL)
		adopt(card, dress(htmx_p_new(), "topic", lattice_room_sidebar_get_topic(sidebar)));
	{
		static const gchar *const labels[] = { "Address", "Encryption", "Who can read history", "Who can join" };
		const gchar *values[4];

		values[0] = lattice_room_sidebar_get_alias(sidebar);
		values[1] = lattice_room_sidebar_get_encryption_label(sidebar);
		values[2] = lattice_room_sidebar_get_history_label(sidebar);
		values[3] = lattice_room_sidebar_get_join_label(sidebar);
		for (i = 0; i < G_N_ELEMENTS(labels); i++)
		{
			HtmxP *p = htmx_p_new();

			dress(p, "setting readonly", NULL);
			adopt(p, span("field-label", labels[i]));
			adopt(p, span("setting-value", values[i] != NULL && *values[i] != '\0' ? values[i] : "\xe2\x80\x94"));
			adopt(card, p);
		}
	}
	{
		g_autofree gchar *link = lattice_room_sidebar_get_permalink(sidebar);

		if (link != NULL)
		{
			HtmxP *p = htmx_p_new();

			dress(p, "setting readonly", NULL);
			adopt(p, span("field-label", "Link to this room"));
			adopt(p, dress(htmx_code_new(), "permalink", link));
			adopt(card, p);
		}
	}
	adopt(part, card);

	/* the entries */
	card = htmx_section_new();
	dress(card, "card", NULL);
	list = htmx_ul_new();
	dress(list, "info-entries", NULL);
	entries = lattice_room_sidebar_get_entries(sidebar);
	for (i = 0; entries != NULL && i < g_list_model_get_n_items(entries); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) e = g_list_model_get_item(entries, i);
		g_autofree gchar *url = entry_url(lattice_room_sidebar_entry_get_kind(e), room_id);
		gint count = lattice_room_sidebar_entry_get_count(e);
		g_autofree gchar *label = count > 0 ? g_strdup_printf("%s (%d)", lattice_room_sidebar_entry_get_label(e), count)
		                                    : g_strdup(lattice_room_sidebar_entry_get_label(e));
		HtmxLi *li;

		/* the link is shown as text above */
		if (lattice_room_sidebar_entry_get_kind(e) == LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK)
			continue;
		li = htmx_li_new();
		if (url != NULL && lattice_room_sidebar_entry_get_sensitive(e))
			adopt(li, lattice_web_pane_link(href, url, lattice_room_sidebar_entry_get_destructive(e)
			                                           ? "info-entry destructive" : "info-entry", label));
		else
		{
			adopt(li, span("info-entry dim", label));
			if (url == NULL)
				adopt(li, span("dim", " \xe2\x80\x94 in the desktop or terminal app"));
		}
		adopt(list, li);
	}
	adopt(card, list);
	adopt(part, card);

	/* the widgets, refreshing while shown */
	{
		GListModel *widgets = lattice_room_sidebar_get_widgets(sidebar);
		HtmxDiv *grid = htmx_div_new();

		show_widgets(self, widgets);
		dress(grid, "widget-grid cols-1", NULL);
		for (i = 0; widgets != NULL && i < g_list_model_get_n_items(widgets); i++)
		{
			g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

			adopt(grid, widget_card(self, w, "room", room_id));
		}
		adopt(part, grid);
		adopt(part, add_form(self, LATTICE_WIDGET_CONTEXT_ROOM, "/room/info/add", "#room-info", "room", room_id));
	}
	if (!pane)
		return finish(part);
	{
		LatticeRoomListItem *item = self->rooms != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
		g_autofree gchar *title = g_strdup_printf("About %s", item != NULL ? lattice_room_list_item_get_name(item)
		                                                                    : room_id);

		return lattice_web_render_pane(self, "room-info-page", title, room_id, finish(part));
	}
}

/* GET /room/info?room=ID[&part=1] */
static HtmxResponse *
handle_room_info(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *room_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	if (room_id == NULL)
		return lattice_web_not_found();
	return lattice_web_html(lattice_web_render_room_info(self, room_id,
	                                                     g_strcmp0(htmx_request_get_query_param(request, "part"),
	                                                               "1") != 0, NULL));
}

/* The room widget @widget_id of @room_id (a room's own or an every-room one). */
static LatticeWidgetInstance *
room_widget(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *widget_id
){
	LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);
	GListModel *widgets = (dashboard != NULL && room_id != NULL) ? lattice_dashboard_get_room_widgets(dashboard,
	                                                                                                  room_id) : NULL;
	guint i;

	for (i = 0; widget_id != NULL && widgets != NULL && i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

		if (g_strcmp0(lattice_widget_instance_get_id(w), widget_id) == 0)
			return w;
	}
	return NULL;
}

/*
 * handle_room_info_change:
 *
 * POST /room/info/add (room, type, every), /room/info/remove (room,
 * widget), /room/info/pin (room, widget: a copy of it on the active
 * dashboard, with its settings).
 */
static HtmxResponse *
handle_room_info_change(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeDashboard *dashboard;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *path;
	g_autoptr(GError) error = NULL;
	const gchar *notice = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	dashboard = lattice_app_get_dashboard(self->app);
	if (room_id == NULL || dashboard == NULL)
		return lattice_web_not_found();
	path = htmx_request_get_path(request);
	if (g_strcmp0(path, "/room/info/add") == 0)
	{
		const gchar *type = lattice_web_valid_id(lattice_web_param(request, "type"));
		gboolean every = g_strcmp0(lattice_web_param(request, "every"), "1") == 0;

		if (type == NULL)
			return lattice_web_not_found();
		if (lattice_dashboard_add_room_widget(dashboard, room_id, every, type, NULL, &error) != NULL)
			notice = "Widget added.";
	}
	else
	{
		const gchar *widget_id = lattice_web_valid_id(lattice_web_param(request, "widget"));
		LatticeWidgetInstance *w = room_widget(self, room_id, widget_id);

		if (w == NULL)
			return lattice_web_not_found();
		if (g_strcmp0(path, "/room/info/remove") == 0)
		{
			if (!lattice_dashboard_remove_room_widget(dashboard, room_id, widget_id))
				return lattice_web_not_found();
			notice = "Widget removed.";
		}
		else
		{
			g_autoptr(GHashTable) config = lattice_widget_instance_dup_config(w);

			if (lattice_dashboard_add_widget(dashboard, lattice_dashboard_get_active(dashboard),
			                                 lattice_widget_instance_get_type_id(w), config, &error) != NULL)
				notice = "Added to the dashboard.";
		}
	}
	return lattice_web_html(lattice_web_render_room_info(self, room_id, FALSE,
	                                                     error != NULL ? error->message : notice));
}

/* ── widget actions ──────────────────────────────────────────────────── */

/* The query a headless "query" command opened: the answer is the query pane. */
static void
on_open_query(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)commands;
	g_object_set_data_full(G_OBJECT(self), "lattice-web-open-query", g_strdup(text != NULL ? text : ""), g_free);
}

/* The headless commands widgets run, made once. */
static LatticeCommands *
headless_commands(
	LatticeWebBackend *self
){
	if (self->commands == NULL)
	{
		self->commands = lattice_commands_new_headless(self->app);
		g_signal_connect(self->commands, "open-query", G_CALLBACK(on_open_query), self);
	}
	return self->commands;
}

/* "Open this link?" with the whole link; it opens only on a click. */
static gchar *
link_page(
	LatticeWebBackend   *self,
	LatticeWidgetAction *action
){
	HtmxSection *card = htmx_section_new();
	const gchar *uri = lattice_widget_action_get_uri(action);
	g_autofree gchar *describe = lattice_widget_action_describe(action);

	dress(card, "card", NULL);
	adopt(card, dress(htmx_p_new(), NULL, "A widget wants to open this link. Open it only if you trust it:"));
	adopt(card, dress(htmx_code_new(), "permalink", uri));
	if (uri != NULL && (g_str_has_prefix(uri, "https://") || g_str_has_prefix(uri, "http://")))
	{
		HtmxA *open = htmx_a_new_with_href(uri);

		htmx_a_set_target(open, "_blank");
		htmx_a_set_rel(open, "noopener noreferrer");
		dress(open, "button-link", "Open in a new tab");
		adopt(card, open);
	}
	else
		adopt(card, dress(htmx_p_new(), "dim", "The browser cannot open this kind of link; copy it instead."));
	adopt(card, lattice_web_pane_link("/", "/dashboard", "header-link", "Back to the dashboard"));
	return lattice_web_render_pane(self, "link-page", describe, NULL, lattice_web_finish(card));
}

/*
 * handle_widget_activate:
 *
 * POST /widget/activate (scope=board|room, id, widget, what=item|row,
 * key=position): carries out the action the widget's own data holds at
 * that position.  The answer replaces the chat pane: the room, the room
 * at the message, the link page, the query pane, or the page the widget
 * is on with what happened.
 */
static HtmxResponse *
handle_widget_activate(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeDashboard *dashboard;
	LatticeWidgetInstance *w = NULL;
	LatticeWidgetData *data;
	LatticeWidgetAction *action = NULL;
	HtmxResponse *gate;
	const gchar *scope;
	const gchar *scope_id;
	const gchar *widget_id;
	const gchar *what;
	gboolean board;
	guint64 index;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	dashboard = lattice_app_get_dashboard(self->app);
	scope = lattice_web_param(request, "scope");
	scope_id = lattice_web_valid_id(lattice_web_param(request, "id"));
	widget_id = lattice_web_valid_id(lattice_web_param(request, "widget"));
	what = lattice_web_param(request, "what");
	board = g_strcmp0(scope, "board") == 0;
	if (dashboard == NULL || scope_id == NULL || widget_id == NULL ||
	    !g_ascii_string_to_unsigned(lattice_web_param(request, "key"), 10, 0, LATTICE_WIDGET_DATA_MAX_ITEMS, &index,
	                                NULL))
		return lattice_web_not_found();

	/* the widget, where the page said it is */
	if (board)
	{
		LatticeDashboardBoard *b = lattice_dashboard_lookup_board(dashboard, scope_id);

		w = b != NULL ? lattice_dashboard_board_lookup(b, widget_id) : NULL;
	}
	else if (g_strcmp0(scope, "room") == 0 && self->rooms != NULL &&
	         lattice_room_list_model_lookup(self->rooms, scope_id) != NULL)
		w = room_widget(self, scope_id, widget_id);
	data = w != NULL ? lattice_widget_instance_get_data(w) : NULL;
	if (data == NULL)
		return lattice_web_not_found();

	/* the action at that position, from the widget's own data */
	if (g_strcmp0(what, "item") == 0 && index < lattice_widget_data_get_n_items(data))
		action = lattice_widget_item_get_action(lattice_widget_data_get_item(data, (guint)index));
	else if (g_strcmp0(what, "row") == 0)
		action = lattice_widget_data_get_row_action(data, (guint)index);
	if (action == NULL)
		return lattice_web_not_found();

	switch (lattice_widget_action_get_kind(action))
	{
	case LATTICE_WIDGET_ACTION_OPEN_ROOM:
	{
		const gchar *room_id = lattice_widget_action_get_room_id(action);

		if (self->rooms != NULL && lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
		{
			g_autofree gchar *chat = NULL;
			g_autofree gchar *rooms = NULL;

			lattice_web_widgets_hide(self);
			lattice_app_open_room(self->app, room_id);
			chat = lattice_web_render_chat(self, room_id, NULL, NULL, NULL);
			rooms = lattice_web_render_rooms(self, room_id, TRUE);
			return lattice_web_html(g_strconcat(chat, rooms, NULL));
		}
		notice = g_strdup("That room is not in your list.");
		break;
	}
	case LATTICE_WIDGET_ACTION_OPEN_EVENT:
		lattice_web_widgets_hide(self);
		return lattice_web_open_event(self, lattice_widget_action_get_room_id(action),
		                              lattice_widget_action_get_event_id(action));
	case LATTICE_WIDGET_ACTION_OPEN_URI:
		return lattice_web_html(link_page(self, action));
	case LATTICE_WIDGET_ACTION_RUN_COMMAND:
	{
		LatticeCommands *commands = headless_commands(self);
		const gchar *said;

		lattice_commands_set_room_id(commands, board ? NULL : scope_id);
		g_object_set_data(G_OBJECT(self), "lattice-web-open-query", NULL);
		if (!lattice_commands_run_headless(commands, lattice_widget_action_get_command(action), &error))
			notice = g_strdup(error->message);
		else if (g_object_get_data(G_OBJECT(self), "lattice-web-open-query") != NULL)
		{
			/* "query": the query pane, with its text */
			if (self->query == NULL)
				(void)lattice_web_render_query(self, FALSE, NULL);
			lattice_query_pane_set_text(self->query, g_object_get_data(G_OBJECT(self), "lattice-web-open-query"));
			g_object_set_data(G_OBJECT(self), "lattice-web-open-query", NULL);
			lattice_web_widgets_hide(self);
			return lattice_web_html(lattice_web_render_query(self, TRUE, NULL));
		}
		else
		{
			said = lattice_minibuffer_get_message(lattice_commands_get_minibuffer(commands));
			notice = g_strdup(said != NULL && *said != '\0' ? said : "Done.");
		}
		break;
	}
	case LATTICE_WIDGET_ACTION_PLUGIN:
	default:
		notice = g_strdup(lattice_widget_instance_activate(w, action, &error) ? "Done." : error->message);
		break;
	}
	if (board)
		return lattice_web_html(lattice_web_render_dashboard(self, scope_id, TRUE, notice));
	return lattice_web_html(lattice_web_render_room_info(self, scope_id, TRUE, notice));
}

/*
 * lattice_web_widgets_register:
 *
 * The dashboard, room info and widget routes.
 */
void
lattice_web_widgets_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/dashboard", handle_dashboard, self);
	htmx_router_post(router, "/dashboard/add", handle_dashboard_change, self);
	htmx_router_post(router, "/dashboard/move", handle_dashboard_change, self);
	htmx_router_post(router, "/dashboard/remove", handle_dashboard_change, self);
	htmx_router_post(router, "/dashboard/board", handle_dashboard_change, self);
	htmx_router_get(router, "/room/info", handle_room_info, self);
	htmx_router_post(router, "/room/info/add", handle_room_info_change, self);
	htmx_router_post(router, "/room/info/remove", handle_room_info_change, self);
	htmx_router_post(router, "/room/info/pin", handle_room_info_change, self);
	htmx_router_post(router, "/widget/activate", handle_widget_activate, self);
}
