/* lattice-tui-dashboard.c - the dashboard, the room info column and widgets
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Three things the terminal draws from the same library models GTK uses
 * (LatticeDashboard, LatticeRoomSidebar, LatticeWidgetInstance):
 *
 *   - the dashboard, in the conversation's place when no room is open:
 *     the active dashboard's widgets as box-drawn cards on its grid
 *     (one column of cards when the grid's cells would be too narrow),
 *     each drawn with lattice_widget_data_render_text();
 *
 *   - the room info column at the right edge (I, room-info), as wide as
 *     ui.tui.room_info_width; on a terminal narrower than
 *     TUI_ROOM_INFO_MIN_COLS it is a box over everything instead
 *     (TUI_OVERLAY_ROOM_SIDEBAR).  Its entries are LatticeRoomSidebar's,
 *     each with its key; under them the room's sidebar widgets;
 *
 *   - the widget overlay (TUI_OVERLAY_WIDGET): one widget's rows (RET
 *     acts on one), its settings, or the list of types to add.
 *
 * A widget refreshes only while it is drawn: every frame collects the
 * widgets it drew (lattice_tui_widgets_frame_begin() / _end()), marks
 * the new ones visible and the ones no longer drawn hidden.
 *
 * Nothing here opens a link: a widget's link is copied (OSC 52) and
 * shown, so the user decides what to do with it.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* a terminal narrower than this boxes the room info instead of a column */
#define TUI_ROOM_INFO_MIN_COLS (100)

/* one grid row of the dashboard, in lines (a card of height 1 is 6 lines, then a gap) */
#define TUI_DASH_ROW_LINES (7)

/* narrower grid cells than this: the cards stack in one column */
#define TUI_DASH_MIN_CELL (16)

/* the settings overlay's own keys, beside the widget's fields */
#define TUI_KEY_TITLE "\x01title"
#define TUI_KEY_REFRESH "\x01refresh"

/* ── small helpers ───────────────────────────────────────────────────── */

/* a line of feedback: the minibuffer's, else the status line */
static void
say(
	LatticeTuiBackend *self,
	const gchar       *text
){
	if (self->minibuffer != NULL)
		lattice_minibuffer_message(self->minibuffer, text);
	else
		lattice_tui_set_status(self, text);
	lattice_tui_queue_redraw(self);
}

/* runs a lattice command for the open room */
static void
run(
	LatticeTuiBackend *self,
	const gchar       *command
){
	lattice_commands_set_room_id(self->commands, self->room_id);
	lattice_commands_run(self->commands, command);
}

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

static gboolean
is_down(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_DOWN) || (!function_key && ch == 'j');
}

static gboolean
is_up(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_UP) || (!function_key && ch == 'k');
}

/* fills @line with @text cut to @width cells, in one style */
static TuiLine *
plain_line(
	const gchar *text,
	gint         width,
	attr_t       attr,
	gshort       pair
){
	TuiLine *line = lattice_tui_line_new(0);
	g_autofree gchar *cut = lattice_tui_ellipsize(text != NULL ? text : "", width);

	lattice_tui_line_add(line, cut, attr, pair);
	return line;
}

/* the widget's state as a short mark for a title: "…" loading, "!" stale */
static const gchar *
state_mark(
	LatticeWidgetInstance *widget
){
	switch (lattice_widget_instance_get_state(widget))
	{
	case LATTICE_WIDGET_STATE_LOADING:
		return "\xe2\x80\xa6";
	case LATTICE_WIDGET_STATE_STALE:
	case LATTICE_WIDGET_STATE_ERROR:
		return "!";
	case LATTICE_WIDGET_STATE_UNAVAILABLE:
		return "\xc3\x97";
	case LATTICE_WIDGET_STATE_IDLE:
	case LATTICE_WIDGET_STATE_READY:
	default:
		return "";
	}
}

/*
 * widget_text:
 *
 * The widget's content as @height lines of @width cells: its data, or
 * what stands in for it (loading, an error, a type that is gone).
 */
static gchar *
widget_text(
	LatticeWidgetInstance *widget,
	gint                   width,
	gint                   height
){
	LatticeWidgetData *data;
	g_autoptr(LatticeWidgetData) stand_in = NULL;

	data = lattice_widget_instance_get_data(widget);
	if (lattice_widget_instance_get_state(widget) == LATTICE_WIDGET_STATE_UNAVAILABLE)
	{
		g_autofree gchar *text = g_strdup_printf("Not available: %s", lattice_widget_instance_get_type_id(widget));

		stand_in = lattice_widget_data_new_empty(text);
		data = stand_in;
	}
	else if (data == NULL && lattice_widget_instance_get_error(widget) != NULL)
	{
		stand_in = lattice_widget_data_new_error(lattice_widget_instance_get_error(widget));
		data = stand_in;
	}
	else if (data == NULL)
	{
		stand_in = lattice_widget_data_new_empty("Loading\xe2\x80\xa6");
		data = stand_in;
	}
	return lattice_widget_data_render_text(data, (guint)MAX(width, 4), (guint)MAX(height, 1));
}

/* ── which widgets are drawn ─────────────────────────────────────────── */

static void
on_widget_changed(
	LatticeWidgetInstance *widget,
	gpointer               user_data
){
	(void)widget;
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* @widget is on screen this frame */
static void
mark_drawn(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget
){
	if (self->frame != NULL && widget != NULL && !g_ptr_array_find(self->frame, widget, NULL))
		g_ptr_array_add(self->frame, widget);
}

/**
 * lattice_tui_widgets_frame_begin:
 * @self: the backend
 *
 * A frame starts: no widget is drawn yet.
 */
void
lattice_tui_widgets_frame_begin(
	LatticeTuiBackend *self
){
	if (self->frame != NULL)
		g_ptr_array_set_size(self->frame, 0);
}

/**
 * lattice_tui_widgets_frame_end:
 * @self: the backend
 *
 * A frame is drawn: the widgets it drew are visible (they refresh, and
 * redraw when they change), the others are hidden.
 */
void
lattice_tui_widgets_frame_end(
	LatticeTuiBackend *self
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	guint i;

	if (self->shown == NULL)
		return;
	/* hide what this frame did not draw */
	g_hash_table_iter_init(&iter, self->shown);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		if (self->frame != NULL && g_ptr_array_find(self->frame, key, NULL))
			continue;
		g_signal_handler_disconnect(key, (gulong)GPOINTER_TO_SIZE(value));
		lattice_widget_instance_set_visible(LATTICE_WIDGET_INSTANCE(key), FALSE);
		g_object_unref(key);
		g_hash_table_iter_remove(&iter);
	}
	if (self->frame == NULL)
		return;
	/* show what it drew for the first time */
	for (i = 0; i < self->frame->len; i++)
	{
		LatticeWidgetInstance *widget = g_ptr_array_index(self->frame, i);
		gulong id;

		if (g_hash_table_contains(self->shown, widget))
			continue;
		id = g_signal_connect(widget, "changed", G_CALLBACK(on_widget_changed), self);
		g_hash_table_insert(self->shown, g_object_ref(widget), GSIZE_TO_POINTER((gsize)id));
		lattice_widget_instance_set_visible(widget, TRUE);
	}
}

/* ── acting on a widget ──────────────────────────────────────────────── */

/*
 * activate:
 *
 * What a widget's row does: open a room or a message, run a command
 * (built-in widgets only), tell its plugin, or (a link) copy and show it.
 */
static void
activate(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget,
	LatticeWidgetAction   *action
){
	g_autoptr(GError) error = NULL;

	if (action == NULL)
		return;
	switch (lattice_widget_action_get_kind(action))
	{
	case LATTICE_WIDGET_ACTION_OPEN_ROOM:
	{
		const gchar *room_id = lattice_widget_action_get_room_id(action);

		lattice_tui_overlay_close(self);
		lattice_tui_open_room(self, room_id);
		if (g_strcmp0(self->room_id, room_id) != 0)
			say(self, "That room is not in your list");
		break;
	}
	case LATTICE_WIDGET_ACTION_OPEN_EVENT:
		lattice_tui_overlay_close(self);
		lattice_tui_query_jump(self, lattice_widget_action_get_room_id(action),
		                       lattice_widget_action_get_event_id(action), 0);
		break;
	case LATTICE_WIDGET_ACTION_OPEN_URI:
	{
		g_autofree gchar *text = NULL;

		/* never opened from here: copied, and shown in full */
		if (lattice_tui_copy_text(self, lattice_widget_action_get_uri(action)))
			text = g_strdup_printf("Link copied: %s", lattice_widget_action_get_uri(action));
		else
			text = g_strdup_printf("Link: %s", lattice_widget_action_get_uri(action));
		say(self, text);
		break;
	}
	case LATTICE_WIDGET_ACTION_RUN_COMMAND:
		lattice_tui_overlay_close(self);
		run(self, lattice_widget_action_get_command(action));
		break;
	case LATTICE_WIDGET_ACTION_PLUGIN:
	default:
		if (widget != NULL && !lattice_widget_instance_activate(widget, action, &error))
			say(self, error->message);
		break;
	}
}

/* the dashboard board that holds @widget, or NULL (a sidebar or page widget) */
static LatticeDashboardBoard *
board_of(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget
){
	LatticeDashboardBoard *board;

	if (self->dash == NULL || widget == NULL)
		return NULL;
	board = lattice_dashboard_get_active(self->dash);
	if (board != NULL && lattice_dashboard_board_lookup(board, lattice_widget_instance_get_id(widget)) != NULL)
		return board;
	return NULL;
}

/* removes a placed widget: from its dashboard, or from the room's sidebar */
static void
remove_widget(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget
){
	LatticeDashboardBoard *board = board_of(self, widget);
	g_autofree gchar *id = g_strdup(lattice_widget_instance_get_id(widget));
	g_autofree gchar *text = g_strdup_printf("Removed %s", lattice_widget_instance_get_title(widget));
	const gchar *room_id;
	gboolean done;

	if (board != NULL)
		done = lattice_dashboard_board_remove(board, id);
	else
	{
		room_id = lattice_widget_instance_get_room_id(widget);
		done = lattice_dashboard_remove_room_widget(self->dash, room_id != NULL ? room_id : self->room_id, id);
	}
	if (g_strcmp0(self->dash_sel, id) == 0)
		g_clear_pointer(&self->dash_sel, g_free);
	say(self, done ? text : "That widget could not be removed");
}

/* grows or shrinks a dashboard card by (@dw, @dh) cells */
static void
resize_widget(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget,
	gint                   dw,
	gint                   dh
){
	LatticeDashboardBoard *board = board_of(self, widget);
	guint col;
	guint row;
	guint w;
	guint h;
	gint nw;
	gint nh;

	if (board == NULL)
	{
		say(self, "Only dashboard cards have a size");
		return;
	}
	lattice_widget_instance_get_geometry(widget, &col, &row, &w, &h);
	nw = CLAMP((gint)w + dw, 1, (gint)lattice_dashboard_board_get_columns(board));
	nh = CLAMP((gint)h + dh, 1, LATTICE_WIDGET_MAX_SPAN);
	lattice_dashboard_board_resize(board, lattice_widget_instance_get_id(widget), (guint)nw, (guint)nh);
	(void)col;
	(void)row;
}

/* ── the widget overlay ──────────────────────────────────────────────── */

/* loads the settings being edited from the widget */
static void
page_load_settings(
	LatticeTuiBackend *self
){
	GHashTable *config;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	g_hash_table_remove_all(self->page_values);
	config = lattice_widget_instance_dup_config(self->page);
	if (config != NULL)
	{
		g_hash_table_iter_init(&iter, config);
		while (g_hash_table_iter_next(&iter, &key, &value))
			g_hash_table_insert(self->page_values, g_strdup(key), g_strdup(value));
		g_hash_table_unref(config);
	}
	g_hash_table_insert(self->page_values, g_strdup(TUI_KEY_TITLE),
	                    g_strdup(lattice_widget_instance_get_custom_title(self->page) != NULL
	                             ? lattice_widget_instance_get_custom_title(self->page) : ""));
	g_hash_table_insert(self->page_values, g_strdup(TUI_KEY_REFRESH),
	                    g_strdup_printf("%u", lattice_widget_instance_get_refresh(self->page)));
}

/*
 * page_open:
 *
 * The widget overlay on @widget (%NULL to add one): @placed when it sits
 * on a dashboard or in a sidebar (it can be removed), at @mode.
 */
static void
page_open(
	LatticeTuiBackend     *self,
	LatticeWidgetInstance *widget,
	gboolean               placed,
	TuiWidgetPage          mode
){
	if (widget != NULL)
		g_object_ref(widget);
	g_clear_object(&self->page);
	self->page = widget;
	self->page_placed = placed;
	self->page_mode = mode;
	lattice_tui_overlay_open(self, TUI_OVERLAY_WIDGET);
	if (mode == TUI_WIDGET_PAGE_SETTINGS && self->page != NULL)
		page_load_settings(self);
}

/* the add page: for the room's sidebar (@room_id) or the active dashboard */
static void
add_open(
	LatticeTuiBackend *self,
	const gchar       *room_id
){
	g_free(self->add_room);
	self->add_room = g_strdup(room_id);
	self->add_every_room = FALSE;
	page_open(self, NULL, FALSE, TUI_WIDGET_PAGE_ADD);
}

/* the types the add page offers */
static GPtrArray *
add_types(
	LatticeTuiBackend *self
){
	return lattice_widget_registry_list_types(lattice_app_get_widget_registry(self->app),
	                                          self->add_room != NULL ? LATTICE_WIDGET_CONTEXT_ROOM
	                                                                 : LATTICE_WIDGET_CONTEXT_DASHBOARD);
}

/* the rows of the items page that RET can act on, with their actions */
static GPtrArray *
item_lines(
	LatticeTuiBackend  *self,
	gint                width,
	GPtrArray         **actions
){
	LatticeWidgetData *data = lattice_widget_instance_get_data(self->page);
	GPtrArray *lines = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;
	guint i;

	*actions = g_ptr_array_new();
	if (data == NULL)
		return lines;
	switch (lattice_widget_data_get_kind(data))
	{
	case LATTICE_WIDGET_DATA_LIST:
	case LATTICE_WIDGET_DATA_LINKS:
	case LATTICE_WIDGET_DATA_KEY_VALUE:
		for (i = 0; i < lattice_widget_data_get_n_items(data); i++)
		{
			LatticeWidgetItem *item = lattice_widget_data_get_item(data, i);
			TuiLine *line = lattice_tui_line_new(0);
			g_autofree gchar *when = NULL;
			const gchar *right;

			lattice_tui_line_add(line, lattice_widget_item_get_title(item), A_BOLD, PAIR_POPUP);
			if (lattice_widget_item_get_subtitle(item) != NULL)
			{
				lattice_tui_line_add(line, "  ", A_NORMAL, PAIR_POPUP);
				lattice_tui_line_add(line, lattice_widget_item_get_subtitle(item), A_NORMAL, PAIR_POPUP_DIM);
			}
			if (lattice_widget_item_get_time(item) > 0)
				when = lattice_text_relative_label(lattice_widget_item_get_time(item), now);
			right = lattice_widget_item_get_value(item) != NULL ? lattice_widget_item_get_value(item)
			        : lattice_widget_item_get_badge(item) != NULL ? lattice_widget_item_get_badge(item) : when;
			if (right != NULL)
				lattice_tui_line_add_right(line, right, A_NORMAL, PAIR_POPUP_DIM);
			g_ptr_array_add(lines, line);
			g_ptr_array_add(*actions, lattice_widget_item_get_action(item));
		}
		break;
	case LATTICE_WIDGET_DATA_TABLE:
		for (i = 0; i < lattice_widget_data_get_n_rows(data); i++)
		{
			g_autoptr(GString) row = g_string_new(NULL);
			guint c;

			for (c = 0; c < lattice_widget_data_get_n_columns(data); c++)
			{
				if (c > 0)
					g_string_append(row, " \xe2\x94\x82 ");
				g_string_append(row, lattice_widget_data_get_cell(data, i, c) != NULL
				                     ? lattice_widget_data_get_cell(data, i, c) : "");
			}
			g_ptr_array_add(lines, plain_line(row->str, width, A_NORMAL, PAIR_POPUP));
			g_ptr_array_add(*actions, lattice_widget_data_get_row_action(data, i));
		}
		break;
	case LATTICE_WIDGET_DATA_TEXT:
	case LATTICE_WIDGET_DATA_STAT:
	case LATTICE_WIDGET_DATA_CHART:
	case LATTICE_WIDGET_DATA_PROGRESS:
	case LATTICE_WIDGET_DATA_EMPTY:
	case LATTICE_WIDGET_DATA_ERROR:
	default:
		break;
	}
	return lines;
}

/* the items page: the rows to act on, or the widget drawn as text */
static void
draw_items(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	g_autoptr(GPtrArray) actions = NULL;
	g_autoptr(GPtrArray) lines = item_lines(self, w - 4, &actions);
	g_autofree gchar *head = NULL;
	g_autofree gchar *when = NULL;
	gint body = h - 6;
	gint i;

	/* the state and when it was refreshed */
	if (lattice_widget_instance_get_updated(self->page) > 0)
		when = lattice_text_relative_label(lattice_widget_instance_get_updated(self->page),
		                                   g_get_real_time() / G_USEC_PER_SEC);
	head = g_strdup_printf("%s%s%s", lattice_widget_instance_get_type_id(self->page),
	                       when != NULL ? " \xc2\xb7 updated " : "", when != NULL ? when : "");
	lattice_tui_draw_text(y + 2, x + 2, w - 4, head, A_NORMAL, PAIR_POPUP_DIM);
	if (lines->len > 0)
	{
		self->ov_sel = CLAMP(self->ov_sel, 0, (gint)lines->len - 1);
		if (self->ov_sel < self->ov_top)
			self->ov_top = self->ov_sel;
		if (self->ov_sel >= self->ov_top + body)
			self->ov_top = self->ov_sel - body + 1;
		for (i = 0; i < body && self->ov_top + i < (gint)lines->len; i++)
		{
			gint n = self->ov_top + i;

			if (n == self->ov_sel)
				lattice_tui_draw_text(y + 4 + i, x + 1, 1, "\xe2\x96\x8c", A_BOLD, PAIR_POPUP_SEL);
			lattice_tui_draw_line(g_ptr_array_index(lines, n), y + 4 + i, x + 2, w - 4);
		}
	}
	else
	{
		g_autofree gchar *text = widget_text(self->page, w - 4, body);
		g_auto(GStrv) rows = g_strsplit(text, "\n", -1);

		for (i = 0; i < body && rows[i] != NULL; i++)
			lattice_tui_draw_text(y + 4 + i, x + 2, w - 4, rows[i], A_NORMAL,
			                      lattice_widget_instance_get_state(self->page) == LATTICE_WIDGET_STATE_ERROR
			                      ? PAIR_ERROR : PAIR_POPUP);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      self->page_placed
	                      ? (board_of(self, self->page) != NULL
	                         ? "RET open \xc2\xb7 r refresh \xc2\xb7 e settings \xc2\xb7 < > + - size \xc2\xb7 X remove \xc2\xb7 Esc"
	                         : "RET open \xc2\xb7 r refresh \xc2\xb7 e settings \xc2\xb7 X remove \xc2\xb7 Esc")
	                      : "RET open \xc2\xb7 r refresh \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* one settings row's label and value */
static void
settings_row(
	LatticeTuiBackend  *self,
	gint                n,
	LatticeWidgetType  *type,
	const gchar       **label,
	const gchar       **key,
	LatticeWidgetField **field
){
	guint fields = type != NULL ? lattice_widget_type_get_n_fields(type) : 0;

	*field = NULL;
	if (n == 0)
	{
		*label = "Title (empty: the default)";
		*key = TUI_KEY_TITLE;
	}
	else if (n <= (gint)fields)
	{
		*field = lattice_widget_type_get_field(type, (guint)(n - 1));
		*label = lattice_widget_field_get_label(*field);
		*key = lattice_widget_field_get_key(*field);
	}
	else if (n == (gint)fields + 1)
	{
		*label = "Refresh every (seconds)";
		*key = TUI_KEY_REFRESH;
	}
	else
	{
		*label = (n == (gint)fields + 2) ? "[ Save ]" : "[ Cancel ]";
		*key = NULL;
	}
	(void)self;
}

/* the settings page: title, the type's fields, refresh, Save, Cancel */
static void
draw_settings(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(self->page);
	gint rows = (type != NULL ? (gint)lattice_widget_type_get_n_fields(type) : 0) + 4;
	const gchar *hint = NULL;
	gint i;

	self->ov_sel = CLAMP(self->ov_sel, 0, rows - 1);
	for (i = 0; i < rows && 3 + i * 2 < h - 4; i++)
	{
		const gchar *label;
		const gchar *key;
		LatticeWidgetField *field;
		const gchar *value;
		gboolean sel = (i == self->ov_sel);

		settings_row(self, i, type, &label, &key, &field);
		value = key != NULL ? g_hash_table_lookup(self->page_values, key) : NULL;
		if (field != NULL && value == NULL)
			value = lattice_widget_field_get_default(field);
		lattice_tui_draw_text(y + 3 + i * 2, x + 2, 28, label, sel ? A_BOLD : A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		if (key != NULL)
		{
			g_autofree gchar *shown = NULL;

			if (sel && self->ov_editing)
				shown = g_strdup_printf("%s\xe2\x96\x8f", self->ov_edit->str);
			else if (field != NULL && lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_TOGGLE)
				shown = g_strdup(g_strcmp0(value, "true") == 0 ? "[x]" : "[ ]");
			else if (field != NULL && lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_CHOICE)
				shown = g_strdup_printf("\xe2\x80\xb9 %s \xe2\x80\xba", value != NULL ? value : "");
			else
				shown = g_strdup(value != NULL ? value : "");
			lattice_tui_draw_text(y + 3 + i * 2, x + 31, w - 33, shown, A_NORMAL,
			                      sel && self->ov_editing ? PAIR_COMPOSER : PAIR_POPUP);
		}
		if (sel && field != NULL)
			hint = lattice_widget_field_get_description(field);
	}
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_BOLD, PAIR_ERROR);
	else if (hint != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, hint, A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      self->ov_editing ? "typing: RET keeps it \xc2\xb7 Esc drops it"
	                                       : "j/k move \xc2\xb7 RET change (h/l a choice) \xc2\xb7 Esc back",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* the add page: every type for the dashboard or the room */
static void
draw_add(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               h,
	gint               w
){
	g_autoptr(GPtrArray) types = add_types(self);
	gint first = (self->add_room != NULL) ? 1 : 0;
	gint rows = (gint)types->len + first;
	gint body = h - 6;
	gint i;

	if (rows == 0)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "No widget types are available.", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	self->ov_sel = CLAMP(self->ov_sel, 0, rows - 1);
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	if (self->ov_sel >= self->ov_top + body)
		self->ov_top = self->ov_sel - body + 1;
	for (i = 0; i < body && self->ov_top + i < rows; i++)
	{
		gint n = self->ov_top + i;
		TuiLine *line;

		if (n == self->ov_sel)
			lattice_tui_draw_text(y + 3 + i, x + 1, 1, "\xe2\x96\x8c", A_BOLD, PAIR_POPUP_SEL);
		if (n < first)
		{
			line = lattice_tui_line_new(0);
			lattice_tui_line_add(line, self->add_every_room ? "[x] " : "[ ] ", A_BOLD, PAIR_POPUP);
			lattice_tui_line_add(line, "for every room (else this room only)", A_NORMAL, PAIR_POPUP);
		}
		else
		{
			LatticeWidgetType *type = g_ptr_array_index(types, n - first);
			g_autofree gchar *about = NULL;
			gint room;

			/* the description gives way to the type's id at the right */
			room = (w - 4) - lattice_tui_text_width(lattice_widget_type_get_name(type)) - 2 -
			       lattice_tui_text_width(lattice_widget_type_get_id(type)) - 2;
			about = lattice_tui_ellipsize(lattice_widget_type_get_description(type) != NULL
			                              ? lattice_widget_type_get_description(type) : "", MAX(room, 1));
			line = lattice_tui_line_new(0);
			lattice_tui_line_add(line, lattice_widget_type_get_name(type), A_BOLD, PAIR_POPUP);
			lattice_tui_line_add(line, "  ", A_NORMAL, PAIR_POPUP);
			lattice_tui_line_add(line, room > 1 ? about : "", A_NORMAL, PAIR_POPUP_DIM);
			lattice_tui_line_add_right(line, lattice_widget_type_get_id(type), A_NORMAL, PAIR_POPUP_DIM);
		}
		lattice_tui_draw_line(line, y + 3 + i, x + 2, w - 4);
		lattice_tui_line_free(line);
	}
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_BOLD, PAIR_ERROR);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "j/k move \xc2\xb7 RET add \xc2\xb7 Esc close", A_NORMAL,
	                      PAIR_POPUP_DIM);
}

/**
 * lattice_tui_widget_overlay_draw:
 * @self: the backend
 *
 * Draws TUI_OVERLAY_WIDGET: a box over everything.
 */
void
lattice_tui_widget_overlay_draw(
	LatticeTuiBackend *self
){
	g_autofree gchar *title = NULL;
	gint y;
	gint x;
	gint h;
	gint w;

	w = 100;
	h = self->rows - 2;
	if (self->page_mode == TUI_WIDGET_PAGE_ADD)
		title = g_strdup(self->add_room != NULL ? "Add a widget to the room's sidebar" : "Add a widget to the dashboard");
	else if (self->page == NULL)
		title = g_strdup("Widget");
	else
		title = g_strdup_printf("%s%s%s", lattice_widget_instance_get_title(self->page),
		                        self->page_mode == TUI_WIDGET_PAGE_SETTINGS ? " \xe2\x80\x94 settings" : "",
		                        state_mark(self->page));
	lattice_tui_draw_box(self, &y, &x, &h, &w, title);
	if (self->page_mode == TUI_WIDGET_PAGE_ADD)
		draw_add(self, y, x, h, w);
	else if (self->page == NULL)
		return;
	else if (self->page_mode == TUI_WIDGET_PAGE_SETTINGS)
		draw_settings(self, y, x, h, w);
	else
	{
		mark_drawn(self, self->page);
		draw_items(self, y, x, h, w);
	}
}

/* Save: the fields, the title and the refresh; back to the items */
static void
settings_save(
	LatticeTuiBackend *self
){
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(self->page);
	g_autoptr(GHashTable) config = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_autoptr(GError) error = NULL;
	const gchar *refresh;
	guint i;
	guint64 seconds = 0;

	for (i = 0; type != NULL && i < lattice_widget_type_get_n_fields(type); i++)
	{
		LatticeWidgetField *field = lattice_widget_type_get_field(type, i);
		const gchar *value = g_hash_table_lookup(self->page_values, lattice_widget_field_get_key(field));

		if (value != NULL)
			g_hash_table_insert(config, g_strdup(lattice_widget_field_get_key(field)), g_strdup(value));
	}
	refresh = g_hash_table_lookup(self->page_values, TUI_KEY_REFRESH);
	if (refresh != NULL && !g_ascii_string_to_unsigned(refresh, 10, 0, G_MAXUINT, &seconds, &error))
	{
		g_free(self->ov_status);
		self->ov_status = g_strdup_printf("Refresh: %s", error->message);
		return;
	}
	if (!lattice_widget_instance_set_config(self->page, config, &error) ||
	    !lattice_widget_instance_set_title(self->page, g_hash_table_lookup(self->page_values, TUI_KEY_TITLE), &error) ||
	    !lattice_widget_instance_set_refresh(self->page, (guint)seconds, &error))
	{
		g_free(self->ov_status);
		self->ov_status = g_strdup(error->message);
		return;
	}
	g_clear_pointer(&self->ov_status, g_free);
	self->page_mode = TUI_WIDGET_PAGE_ITEMS;
	self->ov_sel = 0;
	self->ov_top = 0;
	say(self, "Saved");
}

/* steps a choice field's value by @step */
static void
cycle_choice(
	LatticeTuiBackend  *self,
	LatticeWidgetField *field,
	gint                step
){
	const gchar * const *choices = lattice_widget_field_get_choices(field);
	const gchar *value = g_hash_table_lookup(self->page_values, lattice_widget_field_get_key(field));
	gint n;
	gint at = 0;
	gint i;

	if (choices == NULL || choices[0] == NULL)
		return;
	if (value == NULL)
		value = lattice_widget_field_get_default(field);
	for (n = 0; choices[n] != NULL; n++)
		;
	for (i = 0; i < n; i++)
		if (g_strcmp0(choices[i], value) == 0)
			at = i;
	at = (at + step + n) % n;
	g_hash_table_insert(self->page_values, g_strdup(lattice_widget_field_get_key(field)), g_strdup(choices[at]));
}

static void
settings_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeWidgetType *type = lattice_widget_instance_get_widget_type(self->page);
	gint fields = type != NULL ? (gint)lattice_widget_type_get_n_fields(type) : 0;
	const gchar *label;
	const gchar *key;
	LatticeWidgetField *field;

	settings_row(self, self->ov_sel, type, &label, &key, &field);
	/* typing a value */
	if (self->ov_editing)
	{
		if (!function_key && ch == 27)
			self->ov_editing = FALSE;
		else if (is_enter(ch, function_key))
		{
			g_hash_table_insert(self->page_values, g_strdup(key), g_strdup(self->ov_edit->str));
			self->ov_editing = FALSE;
		}
		else if ((function_key && ch == KEY_BACKSPACE) || (!function_key && (ch == 127 || ch == 8)))
		{
			const gchar *prev = g_utf8_find_prev_char(self->ov_edit->str, self->ov_edit->str + self->ov_edit->len);

			g_string_truncate(self->ov_edit, prev != NULL ? (gsize)(prev - self->ov_edit->str) : 0);
		}
		else if (!function_key && ch >= 32 && g_unichar_validate((gunichar)ch) && self->ov_edit->len < 4096)
			g_string_append_unichar(self->ov_edit, (gunichar)ch);
		return;
	}
	if (!function_key && (ch == 27 || ch == 'q'))
	{
		g_clear_pointer(&self->ov_status, g_free);
		self->page_mode = TUI_WIDGET_PAGE_ITEMS;
		self->ov_sel = 0;
	}
	else if (is_down(ch, function_key) || (!function_key && ch == '\t'))
		self->ov_sel = MIN(self->ov_sel + 1, fields + 3);
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (field != NULL && lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_CHOICE &&
	         ((function_key && (ch == KEY_LEFT || ch == KEY_RIGHT)) || (!function_key && (ch == 'h' || ch == 'l'))))
		cycle_choice(self, field, (ch == KEY_LEFT || ch == 'h') ? -1 : 1);
	else if (is_enter(ch, function_key) || (!function_key && ch == ' '))
	{
		if (key == NULL)
		{
			/* Save or Cancel */
			if (self->ov_sel == fields + 2)
				settings_save(self);
			else
			{
				g_clear_pointer(&self->ov_status, g_free);
				self->page_mode = TUI_WIDGET_PAGE_ITEMS;
				self->ov_sel = 0;
			}
		}
		else if (field != NULL && lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_TOGGLE)
		{
			const gchar *value = g_hash_table_lookup(self->page_values, key);

			if (value == NULL)
				value = lattice_widget_field_get_default(field);
			g_hash_table_insert(self->page_values, g_strdup(key),
			                    g_strdup(g_strcmp0(value, "true") == 0 ? "false" : "true"));
		}
		else if (field != NULL && lattice_widget_field_get_field_type(field) == LATTICE_WIDGET_FIELD_CHOICE)
			cycle_choice(self, field, 1);
		else
		{
			const gchar *value = g_hash_table_lookup(self->page_values, key);

			if (value == NULL && field != NULL)
				value = lattice_widget_field_get_default(field);
			g_string_assign(self->ov_edit, value != NULL ? value : "");
			self->ov_editing = TRUE;
		}
	}
	(void)label;
}

static void
add_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GPtrArray) types = add_types(self);
	gint first = (self->add_room != NULL) ? 1 : 0;
	gint rows = (gint)types->len + first;
	LatticeWidgetType *type;
	LatticeWidgetInstance *widget;
	g_autoptr(GError) error = NULL;

	if (!function_key && (ch == 27 || ch == 'q'))
		lattice_tui_overlay_close(self);
	else if (is_down(ch, function_key))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(rows - 1, 0));
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (is_enter(ch, function_key) || (!function_key && ch == ' '))
	{
		if (self->ov_sel < first)
		{
			self->add_every_room = !self->add_every_room;
			return;
		}
		if (self->ov_sel - first >= (gint)types->len)
			return;
		type = g_ptr_array_index(types, self->ov_sel - first);
		if (self->add_room != NULL)
			widget = lattice_dashboard_add_room_widget(self->dash, self->add_room, self->add_every_room,
			                                           lattice_widget_type_get_id(type), NULL, &error);
		else
			widget = lattice_dashboard_add_widget(self->dash, lattice_dashboard_get_active(self->dash),
			                                      lattice_widget_type_get_id(type), NULL, &error);
		if (widget == NULL)
		{
			g_free(self->ov_status);
			self->ov_status = g_strdup(error->message);
			return;
		}
		if (self->add_room == NULL)
		{
			g_free(self->dash_sel);
			self->dash_sel = g_strdup(lattice_widget_instance_get_id(widget));
		}
		/* settings to fill in first */
		if (lattice_widget_type_get_n_fields(type) > 0)
			page_open(self, widget, TRUE, TUI_WIDGET_PAGE_SETTINGS);
		else
		{
			lattice_tui_overlay_close(self);
			say(self, "Added");
		}
	}
}

static void
items_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GPtrArray) actions = NULL;
	g_autoptr(GPtrArray) lines = item_lines(self, 80, &actions);

	if (!function_key && (ch == 27 || ch == 'q'))
		lattice_tui_overlay_close(self);
	else if (is_down(ch, function_key))
		self->ov_sel = MIN(self->ov_sel + 1, MAX((gint)lines->len - 1, 0));
	else if (is_up(ch, function_key))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (is_enter(ch, function_key))
	{
		if (self->ov_sel < (gint)actions->len && g_ptr_array_index(actions, self->ov_sel) != NULL)
			activate(self, self->page, g_ptr_array_index(actions, self->ov_sel));
	}
	else if (!function_key && ch == 'r')
		lattice_widget_instance_refresh(self->page);
	else if (!function_key && ch == 'e')
	{
		self->page_mode = TUI_WIDGET_PAGE_SETTINGS;
		self->ov_sel = 0;
		page_load_settings(self);
	}
	else if (!function_key && ch == 'X' && self->page_placed)
	{
		remove_widget(self, self->page);
		lattice_tui_overlay_close(self);
	}
	else if (!function_key && self->page_placed && (ch == '<' || ch == '>' || ch == '+' || ch == '-'))
		resize_widget(self, self->page, ch == '>' ? 1 : ch == '<' ? -1 : 0, ch == '+' ? 1 : ch == '-' ? -1 : 0);
}

/**
 * lattice_tui_widget_overlay_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * Returns: %TRUE (the overlay has every key)
 */
gboolean
lattice_tui_widget_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (self->page_mode == TUI_WIDGET_PAGE_ADD)
		add_key(self, ch, function_key);
	else if (self->page == NULL)
		lattice_tui_overlay_close(self);
	else if (self->page_mode == TUI_WIDGET_PAGE_SETTINGS)
		settings_key(self, ch, function_key);
	else
		items_key(self, ch, function_key);
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* ── the dashboard ───────────────────────────────────────────────────── */

/* where a card is, in lines and cells of the dashboard's area */
typedef struct
{
	LatticeWidgetInstance *widget;
	gint                   y;      /* from the top of the grid, unscrolled */
	gint                   x;
	gint                   h;
	gint                   w;
} TuiCard;

static gint
card_order(
	gconstpointer a,
	gconstpointer b
){
	const TuiCard *ca = a;
	const TuiCard *cb = b;
	guint ac;
	guint ar;
	guint bc;
	guint br;
	guint dummy;

	lattice_widget_instance_get_geometry(ca->widget, &ac, &ar, &dummy, &dummy);
	lattice_widget_instance_get_geometry(cb->widget, &bc, &br, &dummy, &dummy);
	if (ar != br)
		return ar < br ? -1 : 1;
	return ac < bc ? -1 : ac > bc ? 1 : 0;
}

/*
 * lay_out:
 *
 * The active dashboard's cards in an area @width cells wide: on its grid,
 * or stacked in reading order when a cell would be narrower than
 * TUI_DASH_MIN_CELL.
 */
static GArray *
lay_out(
	LatticeTuiBackend     *self,
	LatticeDashboardBoard *board,
	gint                   width
){
	GListModel *widgets = lattice_dashboard_board_get_widgets(board);
	GArray *cards = g_array_new(FALSE, TRUE, sizeof(TuiCard));
	guint columns = MAX(1u, lattice_dashboard_board_get_columns(board));
	gint cell = width / (gint)columns;
	gboolean stacked = cell < TUI_DASH_MIN_CELL;
	gint y = 0;
	guint i;

	for (i = 0; i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);
		TuiCard card;

		card.widget = widget;   /* the board keeps it */
		card.y = card.x = card.h = card.w = 0;
		g_array_append_val(cards, card);
	}
	g_array_sort(cards, card_order);
	for (i = 0; i < cards->len; i++)
	{
		TuiCard *card = &g_array_index(cards, TuiCard, i);
		guint col;
		guint row;
		guint w;
		guint h;

		lattice_widget_instance_get_geometry(card->widget, &col, &row, &w, &h);
		if (stacked)
		{
			card->x = 0;
			card->w = width;
			card->y = y;
			card->h = (gint)h * TUI_DASH_ROW_LINES - 1;
			y += card->h + 1;
		}
		else
		{
			card->x = (gint)col * cell;
			card->w = (gint)w * cell - 1;
			card->y = (gint)row * TUI_DASH_ROW_LINES;
			card->h = (gint)h * TUI_DASH_ROW_LINES - 1;
		}
	}
	(void)self;
	return cards;
}

/* the selected card's widget: the one chosen, else the first */
static LatticeWidgetInstance *
selected(
	LatticeTuiBackend     *self,
	LatticeDashboardBoard *board
){
	LatticeWidgetInstance *widget = NULL;
	g_autoptr(GArray) cards = NULL;

	if (board == NULL)
		return NULL;
	if (self->dash_sel != NULL)
		widget = lattice_dashboard_board_lookup(board, self->dash_sel);
	if (widget != NULL)
		return widget;
	cards = lay_out(self, board, 1000);
	if (cards->len == 0)
		return NULL;
	widget = g_array_index(cards, TuiCard, 0).widget;
	g_free(self->dash_sel);
	self->dash_sel = g_strdup(lattice_widget_instance_get_id(widget));
	return widget;
}

/* a text at (y, x) when y is inside [top, bottom) */
static void
clip_text(
	gint         y,
	gint         x,
	gint         width,
	gint         top,
	gint         bottom,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	if (y >= top && y < bottom && width > 0)
		lattice_tui_draw_text(y, x, width, text, attr, pair);
}

/* one card: a rounded box, its title and state, its content */
static void
draw_card(
	LatticeTuiBackend *self,
	const TuiCard     *card,
	gint               y0,
	gint               x0,
	gint               top,
	gint               bottom,
	gboolean           sel
){
	gshort border = sel ? PAIR_ACCENT : PAIR_DIM;
	attr_t battr = sel ? A_BOLD : A_NORMAL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *cut = NULL;
	g_autoptr(GString) rule = g_string_new(NULL);
	g_autofree gchar *text = NULL;
	g_auto(GStrv) rows = NULL;
	gint y = y0 + card->y;
	gint x = x0 + card->x;
	gint inner = card->w - 2;
	gint n_rows;
	gint used;
	gint i;

	if (card->w < 6 || card->h < 3)
		return;
	/* ╭─ Title … ──────╮ */
	title = g_strdup_printf(" %s%s%s ", lattice_widget_instance_get_title(card->widget),
	                        *state_mark(card->widget) != '\0' ? " " : "", state_mark(card->widget));
	cut = lattice_tui_ellipsize(title, MAX(1, inner - 2));
	used = lattice_tui_text_width(cut);
	clip_text(y, x, 2, top, bottom, "\xe2\x95\xad\xe2\x94\x80", battr, border);
	clip_text(y, x + 2, used, top, bottom, cut, A_BOLD, sel ? PAIR_ACCENT : PAIR_VIEW);
	for (i = 0; i < inner - 1 - used; i++)
		g_string_append(rule, "\xe2\x94\x80");
	g_string_append(rule, "\xe2\x95\xae");
	clip_text(y, x + 2 + used, card->w - 2 - used, top, bottom, rule->str, battr, border);

	/* the content, between │ … │ */
	text = widget_text(card->widget, inner - 1, card->h - 2);
	rows = g_strsplit(text, "\n", -1);
	n_rows = (gint)g_strv_length(rows);
	for (i = 1; i < card->h - 1; i++)
	{
		clip_text(y + i, x, 1, top, bottom, "\xe2\x94\x82", battr, border);
		/* the text may have fewer lines than the card */
		if (i - 1 < n_rows && rows[i - 1][0] != '\0')
			clip_text(y + i, x + 2, inner - 1, top, bottom, rows[i - 1], A_NORMAL,
			          lattice_widget_instance_get_state(card->widget) == LATTICE_WIDGET_STATE_ERROR
			          ? PAIR_ERROR : PAIR_VIEW);
		clip_text(y + i, x + card->w - 1, 1, top, bottom, "\xe2\x94\x82", battr, border);
	}

	/* ╰──────╯ */
	g_string_assign(rule, "\xe2\x95\xb0");
	for (i = 0; i < inner; i++)
		g_string_append(rule, "\xe2\x94\x80");
	g_string_append(rule, "\xe2\x95\xaf");
	clip_text(y + card->h - 1, x, card->w, top, bottom, rule->str, battr, border);
	(void)self;
}

/**
 * lattice_tui_dashboard_shown:
 * @self: the backend
 *
 * Whether the main pane is the dashboard: no room is open, with an
 * account (or the demo).
 */
gboolean
lattice_tui_dashboard_shown(
	LatticeTuiBackend *self
){
	return self->dash != NULL && self->room_id == NULL &&
	       (lattice_app_get_demo(self->app) || lattice_app_get_active_account(self->app) != NULL);
}

/**
 * lattice_tui_dashboard_draw:
 * @self: the backend
 * @top: the first row
 * @x: the first column
 * @width: the columns
 * @height: the rows
 *
 * The dashboard in the conversation's place: a header line (the board,
 * the keys), then its cards, scrolled to keep the selected one in view.
 */
void
lattice_tui_dashboard_draw(
	LatticeTuiBackend *self,
	gint               top,
	gint               x,
	gint               width,
	gint               height
){
	LatticeDashboardBoard *board = lattice_dashboard_get_active(self->dash);
	GListModel *boards = lattice_dashboard_get_boards(self->dash);
	LatticeWidgetInstance *sel;
	g_autoptr(GArray) cards = NULL;
	g_autofree gchar *head = NULL;
	guint n_boards = g_list_model_get_n_items(boards);
	guint at = 0;
	guint i;
	gint area;
	gint grid_top;

	lattice_tui_fill(top, x, height, width, PAIR_VIEW);
	lattice_tui_fill(top, x, 1, width, PAIR_HEADER);
	if (board == NULL)
		return;
	for (i = 0; i < n_boards; i++)
	{
		g_autoptr(LatticeDashboardBoard) b = g_list_model_get_item(boards, i);

		if (b == board)
			at = i;
	}
	head = g_strdup_printf("\xe2\x8c\x82 %s  %u/%u", lattice_dashboard_board_get_name(board), at + 1, n_boards);
	lattice_tui_draw_text(top, x + 1, width - 2, head, A_BOLD, PAIR_HEADER);
	if (self->dash_edit)
		lattice_tui_draw_text(top, x + width / 2, width - width / 2 - 1,
		                      "MOVE: h/j/k/l \xc2\xb7 < > + - size \xc2\xb7 Esc done", A_BOLD, PAIR_WARNING);
	else
		lattice_tui_draw_text(top, x + width / 2, width - width / 2 - 1,
		                      self->vi ? "RET open \xc2\xb7 e settings \xc2\xb7 a add \xc2\xb7 m move \xc2\xb7 SPC d n next"
		                               : "arrows \xc2\xb7 RET open \xc2\xb7 C-c w add \xc2\xb7 M-x dashboard-next",
		                      A_NORMAL, PAIR_HEADER);

	grid_top = top + 2;
	area = height - 2;
	cards = lay_out(self, board, width - 2);
	if (cards->len == 0)
	{
		lattice_tui_draw_text(top + height / 2 - 1, x + MAX(0, (width - 23) / 2), width, "This dashboard is empty",
		                      A_BOLD, PAIR_ACCENT);
		lattice_tui_draw_text(top + height / 2 + 1, x + MAX(0, (width - 34) / 2), width,
		                      self->vi ? "a adds a widget (M-x widget-add)" : "C-c w adds a widget (M-x widget-add)",
		                      A_NORMAL, PAIR_DIM);
		return;
	}

	/* keep the selected card in view */
	sel = selected(self, board);
	for (i = 0; i < cards->len; i++)
	{
		TuiCard *card = &g_array_index(cards, TuiCard, i);

		if (card->widget != sel)
			continue;
		if (card->y < self->dash_top)
			self->dash_top = card->y;
		if (card->y + MIN(card->h, area) > self->dash_top + area)
			self->dash_top = card->y + MIN(card->h, area) - area;
	}
	self->dash_top = MAX(0, self->dash_top);

	/* the cards that reach the area, clipped to it */
	for (i = 0; i < cards->len; i++)
	{
		TuiCard *card = &g_array_index(cards, TuiCard, i);

		if (card->y + card->h <= self->dash_top || card->y >= self->dash_top + area)
			continue;
		draw_card(self, card, grid_top - self->dash_top, x + 1, grid_top, grid_top + area, card->widget == sel);
		mark_drawn(self, card->widget);
	}
}

/* the next card in a direction, or (moving) the card itself one cell over */
static void
dash_step(
	LatticeTuiBackend *self,
	gint               dx,
	gint               dy
){
	LatticeDashboardBoard *board = lattice_dashboard_get_active(self->dash);
	LatticeWidgetInstance *sel = selected(self, board);
	LatticeWidgetInstance *next;
	guint col;
	guint row;
	guint w;
	guint h;

	if (sel == NULL)
		return;
	if (self->dash_edit)
	{
		lattice_widget_instance_get_geometry(sel, &col, &row, &w, &h);
		lattice_dashboard_board_move(board, lattice_widget_instance_get_id(sel),
		                             (guint)CLAMP((gint)col + dx, 0,
		                                          MAX(0, (gint)lattice_dashboard_board_get_columns(board) - (gint)w)),
		                             (guint)MAX(0, (gint)row + dy));
		return;
	}
	next = lattice_dashboard_board_find_neighbour(board, lattice_widget_instance_get_id(sel), dx, dy);
	if (next != NULL)
	{
		g_free(self->dash_sel);
		self->dash_sel = g_strdup(lattice_widget_instance_get_id(next));
	}
}

/* the first or the last card */
static void
dash_end(
	LatticeTuiBackend *self,
	gboolean           last
){
	g_autoptr(GArray) cards = lay_out(self, lattice_dashboard_get_active(self->dash), 1000);

	if (cards->len == 0)
		return;
	g_free(self->dash_sel);
	self->dash_sel = g_strdup(lattice_widget_instance_get_id(
		g_array_index(cards, TuiCard, last ? cards->len - 1 : 0).widget));
}

/**
 * lattice_tui_dashboard_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * The dashboard's own keys, before the keymap: in the normal state
 * h/j/k/l (the arrows) move between cards (or, moving, the card), g/G
 * the first and last, RET opens one, e its settings, r refreshes it,
 * a adds, m starts or ends moving, < > + - size it, d d removes it.
 * The emacs profile, which is always typing, gets the arrows and RET
 * while the composer is empty.
 *
 * Returns: whether the key was the dashboard's
 */
gboolean
lattice_tui_dashboard_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeDashboardBoard *board;
	LatticeWidgetInstance *sel;
	gboolean was_d;

	/* no room is open: a focused room info column has nothing to show */
	if (lattice_tui_dashboard_shown(self))
		self->info_focus = FALSE;
	if (!lattice_tui_dashboard_shown(self) || self->overlay != TUI_OVERLAY_NONE ||
	    self->mode == TUI_MODE_FILTER || self->key_count > 0 ||
	    (self->keymap != NULL && lattice_keymap_get_pending(self->keymap) != NULL) ||
	    (self->minibuffer != NULL && lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT))
		return FALSE;
	if (self->vi ? self->mode != TUI_MODE_NORMAL : (self->line->len > 0 || (!function_key && !is_enter(ch, FALSE))))
		return FALSE;
	board = lattice_dashboard_get_active(self->dash);
	sel = selected(self, board);
	was_d = self->dash_d;
	self->dash_d = FALSE;

	/* the arrows, for every profile */
	if (function_key)
	{
		switch (ch)
		{
		case KEY_LEFT: dash_step(self, -1, 0); break;
		case KEY_RIGHT: dash_step(self, 1, 0); break;
		case KEY_UP: dash_step(self, 0, -1); break;
		case KEY_DOWN: dash_step(self, 0, 1); break;
		case KEY_ENTER:
			if (sel != NULL)
				page_open(self, sel, TRUE, TUI_WIDGET_PAGE_ITEMS);
			break;
		default:
			return FALSE;
		}
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (is_enter(ch, FALSE))
	{
		if (sel != NULL)
			page_open(self, sel, TRUE, TUI_WIDGET_PAGE_ITEMS);
		return TRUE;
	}
	if (!self->vi)
		return FALSE;
	switch (ch)
	{
	case 'h': dash_step(self, -1, 0); break;
	case 'l': dash_step(self, 1, 0); break;
	case 'k': dash_step(self, 0, -1); break;
	case 'j': dash_step(self, 0, 1); break;
	case 'G': dash_end(self, TRUE); break;
	case 'a': add_open(self, NULL); break;
	case 'm': self->dash_edit = !self->dash_edit; break;
	case 'e':
		if (sel != NULL)
			page_open(self, sel, TRUE, TUI_WIDGET_PAGE_SETTINGS);
		break;
	case 'r':
		if (sel != NULL)
			lattice_widget_instance_refresh(sel);
		break;
	case '<':
	case '>':
	case '+':
	case '-':
		if (sel != NULL)
			resize_widget(self, sel, ch == '>' ? 1 : ch == '<' ? -1 : 0, ch == '+' ? 1 : ch == '-' ? -1 : 0);
		break;
	case 'd':
		if (was_d && sel != NULL)
			remove_widget(self, sel);
		else
			self->dash_d = TRUE;
		break;
	case 27:
		if (!self->dash_edit)
			return FALSE;
		self->dash_edit = FALSE;
		break;
	default:
		return FALSE;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* ── the room info column ────────────────────────────────────────────── */

/* one row of the room info: a line, and what RET on it does */
typedef enum
{
	TUI_INFO_TEXT,
	TUI_INFO_FAVOURITE,
	TUI_INFO_ENTRY,
	TUI_INFO_WIDGET
} TuiInfoKind;

typedef struct
{
	TuiLine     *line;
	TuiInfoKind  kind;
	gpointer     target;   /* the entry or the widget (the sidebar keeps them) */
} TuiInfoRow;

static void
info_row_clear(
	gpointer data
){
	TuiInfoRow *row = data;

	lattice_tui_line_free(row->line);
}

static void
add_row(
	GArray      *rows,
	TuiLine     *line,
	TuiInfoKind  kind,
	gpointer     target
){
	TuiInfoRow row;

	row.line = line;
	row.kind = kind;
	row.target = target;
	g_array_append_val(rows, row);
}

/* follows the open room: a LatticeRoomSidebar for it, kept up to date */
static void
info_follow(
	LatticeTuiBackend *self
){
	if (self->info != NULL && g_strcmp0(lattice_room_sidebar_get_room_id(self->info), self->room_id) == 0)
		return;
	if (self->info != NULL)
	{
		g_clear_signal_handler(&self->info_changed_id, self->info);
		g_clear_signal_handler(&self->info_widgets_id, lattice_room_sidebar_get_widgets(self->info));
		g_clear_object(&self->info);
	}
	self->info_sel = 0;
	self->info_top = 0;
	if (self->room_id == NULL || lattice_app_get_room(self->app, self->room_id) == NULL)
		return;
	self->info = lattice_room_sidebar_new(self->app, self->room_id);
	self->info_changed_id = g_signal_connect_swapped(self->info, "changed", G_CALLBACK(lattice_tui_queue_redraw), self);
	self->info_widgets_id = g_signal_connect_swapped(lattice_room_sidebar_get_widgets(self->info), "items-changed",
	                                                 G_CALLBACK(lattice_tui_queue_redraw), self);
}

/*
 * info_rows:
 *
 * The room info as rows @width wide, in @pair (@dim for the quieter
 * parts): the name, the badges and topic, Favourite, the entries in
 * their sections, then the room's widgets, each a title row and a few
 * lines of its content.
 */
static GArray *
info_rows(
	LatticeTuiBackend *self,
	gint               width,
	gshort             pair,
	gshort             dim
){
	GArray *rows = g_array_new(FALSE, TRUE, sizeof(TuiInfoRow));
	GListModel *entries = lattice_room_sidebar_get_entries(self->info);
	GListModel *widgets = lattice_room_sidebar_get_widgets(self->info);
	g_autoptr(GPtrArray) segs = g_ptr_array_new();
	g_autoptr(GPtrArray) wrapped = g_ptr_array_new();
	g_autofree gchar *badges = NULL;
	TuiSeg seg;
	TuiLine *line;
	guint section = G_MAXUINT;
	guint i;

	g_array_set_clear_func(rows, info_row_clear);
	/* the name, the address */
	add_row(rows, lattice_tui_line_new(0), TUI_INFO_TEXT, NULL);
	line = plain_line(lattice_room_sidebar_get_name(self->info), width, A_BOLD, pair);
	line->center = TRUE;
	add_row(rows, line, TUI_INFO_TEXT, NULL);
	if (lattice_room_sidebar_get_alias(self->info) != NULL)
	{
		line = plain_line(lattice_room_sidebar_get_alias(self->info), width, A_NORMAL, dim);
		line->center = TRUE;
		add_row(rows, line, TUI_INFO_TEXT, NULL);
	}

	/* the badges and the topic, wrapped */
	badges = g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s", lattice_room_sidebar_get_encryption_label(self->info),
	                         lattice_room_sidebar_get_history_label(self->info),
	                         lattice_room_sidebar_get_join_label(self->info));
	seg.text = badges;
	seg.attr = A_NORMAL;
	seg.pair = lattice_room_sidebar_get_encrypted(self->info) ? PAIR_SUCCESS : dim;
	g_ptr_array_add(segs, &seg);
	lattice_tui_wrap(wrapped, segs, width, 0, 0);
	for (i = 0; i < wrapped->len && i < 3; i++)
		add_row(rows, g_ptr_array_index(wrapped, i), TUI_INFO_TEXT, NULL);
	for (; i < wrapped->len; i++)
		lattice_tui_line_free(g_ptr_array_index(wrapped, i));
	g_ptr_array_set_size(wrapped, 0);
	if (lattice_room_sidebar_get_topic(self->info) != NULL)
	{
		g_autofree gchar *topic = g_utf8_make_valid(lattice_room_sidebar_get_topic(self->info), -1);

		g_ptr_array_set_size(segs, 0);
		seg.text = topic;
		seg.attr = A_NORMAL;
		seg.pair = pair;
		g_ptr_array_add(segs, &seg);
		lattice_tui_wrap(wrapped, segs, width, 0, 0);
		add_row(rows, lattice_tui_line_new(0), TUI_INFO_TEXT, NULL);
		for (i = 0; i < wrapped->len && i < 3; i++)
			add_row(rows, g_ptr_array_index(wrapped, i), TUI_INFO_TEXT, NULL);
		for (; i < wrapped->len; i++)
			lattice_tui_line_free(g_ptr_array_index(wrapped, i));
	}

	/* Favourite */
	add_row(rows, lattice_tui_line_new(0), TUI_INFO_TEXT, NULL);
	line = lattice_tui_line_new(0);
	lattice_tui_line_add(line, " F  ", A_BOLD, dim);
	lattice_tui_line_add(line, "Favourite", A_NORMAL, pair);
	lattice_tui_line_add_right(line, lattice_room_sidebar_get_favourite(self->info) ? "[x]" : "[ ]", A_BOLD, pair);
	add_row(rows, line, TUI_INFO_FAVOURITE, NULL);

	/* the entries, a blank line between sections */
	for (i = 0; i < g_list_model_get_n_items(entries); i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);
		g_autofree gchar *key = g_strdup_printf(" %s  ", lattice_room_sidebar_entry_get_key(entry));
		gboolean sensitive = lattice_room_sidebar_entry_get_sensitive(entry);

		if (lattice_room_sidebar_entry_get_section(entry) != section)
		{
			add_row(rows, lattice_tui_line_new(0), TUI_INFO_TEXT, NULL);
			section = lattice_room_sidebar_entry_get_section(entry);
		}
		line = lattice_tui_line_new(0);
		lattice_tui_line_add(line, key, A_BOLD, dim);
		lattice_tui_line_add(line, lattice_room_sidebar_entry_get_label(entry), A_NORMAL,
		                     !sensitive ? dim : lattice_room_sidebar_entry_get_destructive(entry) ? PAIR_ERROR : pair);
		if (lattice_room_sidebar_entry_get_count(entry) > 0)
		{
			g_autofree gchar *count = g_strdup_printf("%d", lattice_room_sidebar_entry_get_count(entry));

			lattice_tui_line_add_right(line, count, A_NORMAL, dim);
		}
		add_row(rows, line, TUI_INFO_ENTRY, entry);   /* the model keeps the entry */
	}

	/* the room's widgets */
	add_row(rows, lattice_tui_line_new(0), TUI_INFO_TEXT, NULL);
	line = lattice_tui_line_new(0);
	lattice_tui_line_add(line, "Widgets", A_BOLD | A_UNDERLINE, pair);
	lattice_tui_line_add_right(line, "a add", A_NORMAL, dim);
	add_row(rows, line, TUI_INFO_TEXT, NULL);
	if (g_list_model_get_n_items(widgets) == 0)
		add_row(rows, plain_line("None yet.", width, A_NORMAL, dim), TUI_INFO_TEXT, NULL);
	for (i = 0; i < g_list_model_get_n_items(widgets); i++)
	{
		g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);
		g_autofree gchar *title = g_strdup_printf("\xe2\x96\xb8 %s %s", lattice_widget_instance_get_title(widget),
		                                          state_mark(widget));
		g_autofree gchar *text = widget_text(widget, width - 2, 4);
		g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
		guint l;

		add_row(rows, plain_line(title, width, A_BOLD, pair), TUI_INFO_WIDGET, widget);  /* the model keeps it */
		for (l = 0; lines[l] != NULL && lines[l][0] != '\0'; l++)
		{
			line = lattice_tui_line_new(2);
			lattice_tui_line_add(line, lines[l], A_NORMAL, dim);
			add_row(rows, line, TUI_INFO_TEXT, NULL);
		}
		mark_drawn(self, widget);
	}
	return rows;
}

/* the selectable rows' positions in @rows */
static GArray *
selectable(
	GArray *rows
){
	GArray *at = g_array_new(FALSE, FALSE, sizeof(guint));
	guint i;

	for (i = 0; i < rows->len; i++)
		if (g_array_index(rows, TuiInfoRow, i).kind != TUI_INFO_TEXT)
			g_array_append_val(at, i);
	return at;
}

/* draws the info rows into (y, x, h, w), the selected one marked when @focused */
static void
draw_info_rows(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               h,
	gint               w,
	gshort             pair,
	gshort             dim,
	gboolean           focused
){
	g_autoptr(GArray) rows = info_rows(self, w, pair, dim);
	g_autoptr(GArray) at = selectable(rows);
	gint sel_row = -1;
	gint i;

	if (at->len > 0)
	{
		self->info_sel = CLAMP(self->info_sel, 0, (gint)at->len - 1);
		sel_row = (gint)g_array_index(at, guint, self->info_sel);
	}
	if (focused && sel_row >= 0)
	{
		if (sel_row < self->info_top)
			self->info_top = sel_row;
		if (sel_row >= self->info_top + h)
			self->info_top = sel_row - h + 1;
	}
	self->info_top = CLAMP(self->info_top, 0, MAX(0, (gint)rows->len - h));
	for (i = 0; i < h && self->info_top + i < (gint)rows->len; i++)
	{
		gint n = self->info_top + i;

		if (focused && n == sel_row)
			lattice_tui_draw_text(y + i, x - 1, 1, "\xe2\x96\x8c", A_BOLD, PAIR_ACCENT);
		lattice_tui_draw_line(g_array_index(rows, TuiInfoRow, n).line, y + i, x, w);
	}
	(void)dim;
}

/**
 * lattice_tui_room_info_width:
 * @self: the backend
 *
 * Returns: how wide the room info column is this frame (0: not shown)
 */
gint
lattice_tui_room_info_width(
	LatticeTuiBackend *self
){
	gint width;

	if (!self->info_open || self->room_id == NULL || self->cols < TUI_ROOM_INFO_MIN_COLS)
		return 0;
	info_follow(self);
	if (self->info == NULL)
		return 0;
	width = (gint)lattice_config_get_int(lattice_app_get_config(self->app), "ui.tui.room_info_width");
	return CLAMP(width, 24, self->cols / 3);
}

/**
 * lattice_tui_room_info_draw:
 * @self: the backend
 * @x: the column's first column
 * @width: its width
 * @height: its rows
 *
 * The room info column at the right edge.
 */
void
lattice_tui_room_info_draw(
	LatticeTuiBackend *self,
	gint               x,
	gint               width,
	gint               height
){
	lattice_tui_fill(0, x, height, width, PAIR_SIDEBAR);
	lattice_tui_fill(0, x, 1, width, PAIR_HEADER);
	lattice_tui_draw_text(0, x + 1, width - 2, "Room info", A_BOLD, PAIR_HEADER);
	lattice_tui_draw_text(0, x + width - 10, 9, self->info_focus ? "Esc back" : "I focus", A_NORMAL, PAIR_HEADER);
	if (self->info == NULL)
		return;
	draw_info_rows(self, 1, x + 2, height - 2, width - 3, PAIR_SIDEBAR, PAIR_SIDEBAR_DIM, self->info_focus);
	if (self->info_focus)
		lattice_tui_draw_text(height - 1, x + 1, width - 2, "j/k \xc2\xb7 RET \xc2\xb7 a add \xc2\xb7 r X widget \xc2\xb7 q close",
		                      A_NORMAL, PAIR_SIDEBAR_DIM);
}

/**
 * lattice_tui_room_sidebar_overlay_draw:
 * @self: the backend
 *
 * The room info boxed over everything, on a terminal too narrow for the
 * column.
 */
void
lattice_tui_room_sidebar_overlay_draw(
	LatticeTuiBackend *self
){
	gint y;
	gint x;
	gint h;
	gint w;

	w = 60;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Room info");
	info_follow(self);
	if (self->info == NULL)
	{
		lattice_tui_draw_text(y + 3, x + 2, w - 4, "Open a room first.", A_NORMAL, PAIR_POPUP_DIM);
		return;
	}
	draw_info_rows(self, y + 2, x + 2, h - 4, w - 4, PAIR_POPUP, PAIR_POPUP_DIM, TRUE);
	lattice_tui_draw_text(y + h - 1, x + 2, w - 4, "j/k \xc2\xb7 RET \xc2\xb7 a add \xc2\xb7 r X widget \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/**
 * lattice_tui_room_info_toggle:
 * @self: the backend
 *
 * The room-info command (I, Alt+i): shows the column and gives it the
 * keys, gives an unfocused column the keys, hides a focused one.  On a
 * narrow terminal it opens the boxed room info instead.
 */
void
lattice_tui_room_info_toggle(
	LatticeTuiBackend *self
){
	if (self->room_id == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	if (self->cols < TUI_ROOM_INFO_MIN_COLS)
	{
		lattice_tui_overlay_open(self, TUI_OVERLAY_ROOM_SIDEBAR);
		return;
	}
	if (!self->info_open)
		self->info_open = self->info_focus = TRUE;
	else if (!self->info_focus)
		self->info_focus = TRUE;
	else
		self->info_open = self->info_focus = FALSE;
	lattice_tui_queue_redraw(self);
}

/* leaves the room info (the column stays up, unfocused; the box closes) */
static void
info_leave(
	LatticeTuiBackend *self
){
	self->info_focus = FALSE;
	if (self->overlay == TUI_OVERLAY_ROOM_SIDEBAR)
		lattice_tui_overlay_close(self);
}

/* the composer holds @text, being typed; never over what is written there */
static void
compose(
	LatticeTuiBackend *self,
	const gchar       *text
){
	if (self->line->len > 0 && g_strcmp0(self->line->str, text) != 0)
	{
		say(self, "The composer holds a message: send or clear it first");
		return;
	}
	info_leave(self);
	lattice_tui_composer_set_text(self, text);
	self->mode = TUI_MODE_INSERT;
}

/* the page widget of an entry (Files, Polls, Extensions) */
static void
open_entry_page(
	LatticeTuiBackend           *self,
	LatticeRoomSidebarEntryKind  kind
){
	g_autoptr(LatticeWidgetInstance) widget = lattice_room_sidebar_create_page_widget(self->info, kind);

	if (widget == NULL)
		return;
	info_leave(self);
	page_open(self, widget, FALSE, TUI_WIDGET_PAGE_ITEMS);
}

/* what an entry does */
static void
entry_activate(
	LatticeTuiBackend       *self,
	LatticeRoomSidebarEntry *entry
){
	if (!lattice_room_sidebar_entry_get_sensitive(entry))
	{
		say(self, "You cannot do that in this room");
		return;
	}
	switch (lattice_room_sidebar_entry_get_kind(entry))
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
		compose(self, "/invite ");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		info_leave(self);
		lattice_tui_overlay_open(self, TUI_OVERLAY_ROOM_INFO);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		info_leave(self);
		lattice_tui_threads_open(self);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		info_leave(self);
		run(self, "pinned-messages");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		open_entry_page(self, lattice_room_sidebar_entry_get_kind(entry));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		info_leave(self);
		run(self, "search-room");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
	{
		g_autofree gchar *link = lattice_room_sidebar_get_permalink(self->info);
		g_autofree gchar *text = g_strdup_printf("Link copied: %s", link != NULL ? link : "");

		if (link != NULL && lattice_tui_copy_text(self, link))
			say(self, text);
		else
			say(self, "This room has no link");
		break;
	}
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		compose(self, "/export org ");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
		/* Enter sends it: leaving is never one key */
		compose(self, "/leave");
		break;
	default:
		break;
	}
}

/* the selected row */
static TuiInfoRow *
info_selected(
	LatticeTuiBackend *self,
	GArray            *rows,
	GArray            *at
){
	if (at->len == 0)
		return NULL;
	self->info_sel = CLAMP(self->info_sel, 0, (gint)at->len - 1);
	return &g_array_index(rows, TuiInfoRow, g_array_index(at, guint, self->info_sel));
}

/**
 * lattice_tui_room_info_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * The room info's keys while it has them: j/k (the arrows) and RET, an
 * entry's own key, F Favourite, a add a widget, r refresh and X remove
 * the selected widget, Esc leave, q / I close.
 *
 * Returns: whether the key was taken (all but Ctrl+C while focused)
 */
gboolean
lattice_tui_room_info_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GArray) rows = NULL;
	g_autoptr(GArray) at = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *entries;
	TuiInfoRow *row;
	guint i;

	if (!function_key && ch == 3)
		return FALSE;
	info_follow(self);
	if (self->info == NULL)
	{
		info_leave(self);
		self->info_open = FALSE;
		return TRUE;
	}
	rows = info_rows(self, 40, PAIR_SIDEBAR, PAIR_SIDEBAR_DIM);
	at = selectable(rows);
	row = info_selected(self, rows, at);
	lattice_tui_queue_redraw(self);

	if (!function_key && (ch == 27 || ch == '\t'))
		info_leave(self);
	else if (!function_key && (ch == 'q' || ch == 'I'))
	{
		info_leave(self);
		self->info_open = FALSE;
	}
	else if (is_down(ch, function_key))
		self->info_sel = MIN(self->info_sel + 1, MAX((gint)at->len - 1, 0));
	else if (is_up(ch, function_key))
		self->info_sel = MAX(self->info_sel - 1, 0);
	else if (!function_key && ch == 'F')
	{
		if (!lattice_room_sidebar_set_favourite(self->info, !lattice_room_sidebar_get_favourite(self->info), &error))
			say(self, error->message);
	}
	else if (!function_key && ch == 'a')
	{
		g_autofree gchar *room_id = g_strdup(self->room_id);

		info_leave(self);
		add_open(self, room_id);
	}
	else if (!function_key && (ch == 'r' || ch == 'X') && row != NULL && row->kind == TUI_INFO_WIDGET)
	{
		if (ch == 'r')
			lattice_widget_instance_refresh(row->target);
		else
			remove_widget(self, row->target);
	}
	else if (is_enter(ch, function_key) && row != NULL)
	{
		switch (row->kind)
		{
		case TUI_INFO_FAVOURITE:
			if (!lattice_room_sidebar_set_favourite(self->info, !lattice_room_sidebar_get_favourite(self->info),
			                                        &error))
				say(self, error->message);
			break;
		case TUI_INFO_ENTRY:
			entry_activate(self, row->target);
			break;
		case TUI_INFO_WIDGET:
			info_leave(self);
			page_open(self, row->target, TRUE, TUI_WIDGET_PAGE_ITEMS);
			break;
		case TUI_INFO_TEXT:
		default:
			break;
		}
	}
	else if (!function_key)
	{
		/* an entry's own key */
		entries = lattice_room_sidebar_get_entries(self->info);
		for (i = 0; i < g_list_model_get_n_items(entries); i++)
		{
			g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);
			const gchar *key = lattice_room_sidebar_entry_get_key(entry);

			if (key != NULL && (gunichar)ch == g_utf8_get_char(key) && *g_utf8_next_char(key) == '\0')
			{
				entry_activate(self, entry);
				break;
			}
		}
	}
	return TRUE;
}

/* ── commands ────────────────────────────────────────────────────────── */

#define BACKEND(commands) ((LatticeTuiBackend *)g_object_get_data(G_OBJECT(commands), "lattice-backend"))

static void
cmd_dashboard(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);
	const gchar *how = user_data;
	LatticeDashboardBoard *board;
	LatticeWidgetInstance *sel;
	g_autoptr(GError) error = NULL;

	if (self == NULL || self->dash == NULL)
		return;
	board = lattice_dashboard_get_active(self->dash);
	if (strcmp(how, "show") == 0)
	{
		lattice_tui_overlay_close(self);
		self->info_focus = FALSE;
		lattice_tui_open_room(self, NULL);
		if (self->vi)
			self->mode = TUI_MODE_NORMAL;
	}
	else if (strcmp(how, "add") == 0)
	{
		g_autofree gchar *room_id = g_strdup(self->room_id);

		add_open(self, room_id);
	}
	else if (strcmp(how, "refresh") == 0)
	{
		if (lattice_tui_dashboard_shown(self) && (sel = selected(self, board)) != NULL)
			lattice_widget_instance_refresh(sel);
		else if (self->info != NULL)
		{
			GListModel *widgets = lattice_room_sidebar_get_widgets(self->info);
			guint i;

			for (i = 0; i < g_list_model_get_n_items(widgets); i++)
			{
				g_autoptr(LatticeWidgetInstance) widget = g_list_model_get_item(widgets, i);

				lattice_widget_instance_refresh(widget);
			}
		}
	}
	else if (strcmp(how, "edit") == 0)
	{
		if (!lattice_tui_dashboard_shown(self))
			lattice_tui_open_room(self, NULL);
		self->dash_edit = !self->dash_edit;
	}
	else if (strcmp(how, "next") == 0)
	{
		GListModel *boards = lattice_dashboard_get_boards(self->dash);
		guint n = g_list_model_get_n_items(boards);
		guint i;

		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticeDashboardBoard) b = g_list_model_get_item(boards, i);

			if (b == board)
			{
				g_autoptr(LatticeDashboardBoard) next = g_list_model_get_item(boards, (i + 1) % n);

				lattice_dashboard_set_active(self->dash, lattice_dashboard_board_get_id(next));
				break;
			}
		}
		g_clear_pointer(&self->dash_sel, g_free);
		self->dash_top = 0;
		lattice_tui_open_room(self, NULL);
	}
	else if (strcmp(how, "reset") == 0)
	{
		lattice_dashboard_reset(self->dash);
		g_clear_pointer(&self->dash_sel, g_free);
		say(self, "The dashboards are back to the default");
	}
	else if (strcmp(how, "new") == 0)
	{
		board = lattice_dashboard_add_board(self->dash, argument != NULL && *argument != '\0' ? argument : "Dashboard",
		                                    &error);
		if (board == NULL)
			say(self, error->message);
		else
		{
			lattice_dashboard_set_active(self->dash, lattice_dashboard_board_get_id(board));
			lattice_tui_open_room(self, NULL);
		}
	}
	else if (strcmp(how, "rename") == 0)
	{
		if (argument == NULL || *argument == '\0')
			say(self, "M-x dashboard-rename NAME");
		else if (!lattice_dashboard_board_rename(board, argument, &error))
			say(self, error->message);
	}
	else if (strcmp(how, "columns") == 0)
	{
		guint64 n = 0;

		if (argument == NULL || !g_ascii_string_to_unsigned(argument, 10, 1, LATTICE_WIDGET_MAX_SPAN, &n, NULL))
			say(self, "M-x dashboard-columns N (1 to 12)");
		else
			lattice_dashboard_board_set_columns(board, (guint)n);
	}
	else if (strcmp(how, "remove") == 0)
	{
		if (!lattice_dashboard_remove_board(self->dash, lattice_dashboard_board_get_id(board), &error))
			say(self, error->message);
		g_clear_pointer(&self->dash_sel, g_free);
	}
	lattice_tui_queue_redraw(self);
}

static void
cmd_room(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);
	const gchar *what = user_data;
	LatticeRoomSidebarEntry *entry;

	(void)argument;
	if (self == NULL)
		return;
	if (strcmp(what, "info") == 0)
	{
		lattice_tui_room_info_toggle(self);
		return;
	}
	info_follow(self);
	if (self->info == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	entry = lattice_room_sidebar_lookup_entry(self->info,
	                                          strcmp(what, "people") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE
	                                          : strcmp(what, "files") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_FILES
	                                          : strcmp(what, "polls") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_POLLS
	                                          : strcmp(what, "extensions") == 0 ? LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS
	                                          : LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK);
	if (entry != NULL)
		entry_activate(self, entry);
	lattice_tui_queue_redraw(self);
}

/**
 * lattice_tui_dashboard_register:
 * @self: the backend
 *
 * The dashboard's and the room info's commands (the registry's
 * "lattice-backend" is @self).
 */
void
lattice_tui_dashboard_register(
	LatticeTuiBackend *self
){
	static const struct
	{
		const gchar *name;
		const gchar *help;
		const gchar *how;
	} dash[] = {
		{ "dashboard", "The dashboard (closes the room)", "show" },
		{ "widget-add", "Add a widget: to the dashboard, or to the open room's sidebar", "add" },
		{ "widget-refresh", "Refresh the selected card (in a room: its sidebar widgets)", "refresh" },
		{ "dashboard-edit", "Move cards with h/j/k/l, size them with < > + -", "edit" },
		{ "dashboard-next", "The next dashboard", "next" },
		{ "dashboard-reset", "Every dashboard back to the default", "reset" },
		{ "dashboard-new", "A new dashboard (M-x dashboard-new NAME)", "new" },
		{ "dashboard-rename", "Rename this dashboard (M-x dashboard-rename NAME)", "rename" },
		{ "dashboard-columns", "This dashboard's columns (M-x dashboard-columns N)", "columns" },
		{ "dashboard-remove", "Remove this dashboard (not the last)", "remove" },
	}, room[] = {
		{ "room-info", "Show, focus or hide the room info column", "info" },
		{ "room-people", "The room's details and members", "people" },
		{ "room-files", "The room's files", "files" },
		{ "room-polls", "The room's polls", "polls" },
		{ "room-extensions", "The room's widgets (m.widget)", "extensions" },
		{ "copy-room-link", "Copy a link to the room", "link" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(dash); i++)
		lattice_commands_register(self->commands, dash[i].name, dash[i].help, cmd_dashboard, (gpointer)dash[i].how,
		                          NULL);
	for (i = 0; i < G_N_ELEMENTS(room); i++)
		lattice_commands_register(self->commands, room[i].name, room[i].help, cmd_room, (gpointer)room[i].how, NULL);
}

/* ── set up ──────────────────────────────────────────────────────────── */

/**
 * lattice_tui_dashboard_init:
 * @self: the backend
 *
 * Follows the app's dashboards; redraws when they change.
 */
void
lattice_tui_dashboard_init(
	LatticeTuiBackend *self
){
	self->dash = g_object_ref(lattice_app_get_dashboard(self->app));
	self->dash_changed_id = g_signal_connect_swapped(self->dash, "changed", G_CALLBACK(lattice_tui_queue_redraw), self);
	self->shown = g_hash_table_new(NULL, NULL);
	self->frame = g_ptr_array_new();
	self->page_values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * lattice_tui_dashboard_free:
 * @self: the backend
 *
 * Hides every widget and lets go of the models (before the app goes).
 */
void
lattice_tui_dashboard_free(
	LatticeTuiBackend *self
){
	if (self->frame != NULL)
	{
		lattice_tui_widgets_frame_begin(self);
		lattice_tui_widgets_frame_end(self);
	}
	g_clear_pointer(&self->shown, g_hash_table_unref);
	g_clear_pointer(&self->frame, g_ptr_array_unref);
	g_clear_pointer(&self->page_values, g_hash_table_unref);
	g_clear_object(&self->page);
	if (self->info != NULL)
	{
		g_clear_signal_handler(&self->info_changed_id, self->info);
		g_clear_signal_handler(&self->info_widgets_id, lattice_room_sidebar_get_widgets(self->info));
		g_clear_object(&self->info);
	}
	if (self->dash != NULL)
		g_clear_signal_handler(&self->dash_changed_id, self->dash);
	g_clear_object(&self->dash);
	g_clear_pointer(&self->dash_sel, g_free);
	g_clear_pointer(&self->add_room, g_free);
}
