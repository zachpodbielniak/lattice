/* lattice-tui-query.c - search results and the query pane (terminal)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two things only a frontend can do for search:
 *
 *   jumping    a result chosen in the minibuffer (::open-event) opens its
 *              room, has liblattice load history back to it
 *              (lattice_app_reveal_event_async()) and asks the timeline to
 *              bring the message to the top of the pane, marked with a
 *              bar in the margin (lattice-tui-timeline.c, jump_event_id);
 *   the pane   C-c q (::open-query): an overlay with the query (coloured
 *              as LQL), the status line, an error under the query, the
 *              chart as text bars when the query asks for one, and the
 *              result as a table.
 *
 * Keys: typing edits, Enter runs (or, with the result of this very
 * query shown, jumps to the selected message), Up/Down and PgUp/PgDn
 * select, Ctrl+P / Ctrl+N (or Alt+P / Alt+N) step through past queries,
 * Tab completes, Ctrl+S saves (a name, then Enter), C-c C-f saves as a
 * smart folder (a name, then Enter), Ctrl+G stops a
 * running query, Esc closes.  State and decisions live in
 * LatticeQueryPane (liblattice); this file draws.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* Widest a table column is drawn. */
#define QUERY_COLUMN_MAX (40)

/* ── jumping ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeTuiBackend *self;   /* ref */
	gchar             *room_id;
	gchar             *event_id;
} Jump;

static void
on_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Jump *jump = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_app_reveal_event_finish(LATTICE_APP(source), result, &error) >= 0 &&
	    g_strcmp0(jump->self->room_id, jump->room_id) == 0)
	{
		g_free(jump->self->jump_event_id);
		jump->self->jump_event_id = g_strdup(jump->event_id);
		jump->self->jump_scrolled = FALSE;
		lattice_tui_set_status(jump->self, "found \xe2\x80\x94 End returns to the newest");
	}
	else if (error != NULL)
		lattice_tui_set_status(jump->self, error->message);
	lattice_tui_queue_redraw(jump->self);
	g_object_unref(jump->self);
	g_free(jump->room_id);
	g_free(jump->event_id);
	g_free(jump);
}

/**
 * lattice_tui_query_jump:
 * @self: the backend
 * @room_id: the message's room
 * @event_id: the message
 * @ts_ms: when it was sent, or 0
 *
 * Shows the room and scrolls to the message once its history is loaded.
 */
void
lattice_tui_query_jump(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	gint64             ts_ms
){
	Jump *jump;

	if (self->overlay == TUI_OVERLAY_QUERY)
		lattice_tui_overlay_close(self);
	lattice_tui_open_room(self, room_id);
	self->mode = self->vi ? TUI_MODE_NORMAL : TUI_MODE_INSERT;
	jump = g_new0(Jump, 1);
	jump->self = g_object_ref(self);
	jump->room_id = g_strdup(room_id);
	jump->event_id = g_strdup(event_id);
	lattice_tui_set_status(self, "loading the room's history\xe2\x80\xa6");
	lattice_app_reveal_event_async(self->app, room_id, event_id, ts_ms, NULL, on_revealed, jump);
}

/* ── the pane ────────────────────────────────────────────────────────── */

static void
on_pane_changed(
	LatticeQueryPane *pane,
	gpointer          user_data
){
	(void)pane;
	lattice_tui_queue_redraw(user_data);
}

/**
 * open_query:
 * @self: the backend
 * @query: (nullable): the query to show; run at once when not empty
 *
 * Opens the query pane (C-c q, a saved or past query, RET on a summary).
 */
static void
open_query(
	LatticeTuiBackend *self,
	const gchar       *query,
	gboolean           run
){
	if (self->query == NULL)
	{
		self->query = lattice_query_pane_new(lattice_app_get_query_engine(self->app));
		self->query_changed_id = g_signal_connect(self->query, "changed", G_CALLBACK(on_pane_changed), self);
	}
	/* the overlay first: opening one empties the editor */
	lattice_tui_overlay_open(self, TUI_OVERLAY_QUERY);
	g_string_assign(self->ov_edit, query != NULL ? query : "");
	lattice_query_pane_set_text(self->query, self->ov_edit->str);
	g_clear_pointer(&self->query_ran, g_free);
	if (run && self->ov_edit->len > 0)
	{
		self->query_ran = g_strdup(self->ov_edit->str);
		lattice_query_pane_run(self->query);
	}
	lattice_tui_queue_redraw(self);
}

/* @query is run at once; NULL or "" opens an empty pane. */
void
lattice_tui_query_open(
	LatticeTuiBackend *self,
	const gchar       *query
){
	open_query(self, query, TRUE);
}

/* One that a model wrote: the user reads it first, and runs it with Enter. */
void
lattice_tui_query_propose(
	LatticeTuiBackend *self,
	const gchar       *query
){
	open_query(self, query, FALSE);
}

void
lattice_tui_query_free(
	LatticeTuiBackend *self
){
	if (self->query != NULL && self->query_changed_id != 0)
		g_signal_handler_disconnect(self->query, self->query_changed_id);
	g_clear_object(&self->query);
	g_free(self->query_ran);
	g_free(self->jump_event_id);
	if (self->query_name != NULL)
		g_string_free(self->query_name, TRUE);
	self->query_name = NULL;
}

/* The colour of an LQL span kind. */
static void
span_style(
	const gchar *kind,
	attr_t      *attr,
	gshort      *pair
){
	*attr = A_NORMAL;
	*pair = PAIR_COMPOSER;
	if (g_strcmp0(kind, "command") == 0 || g_strcmp0(kind, "source") == 0 || g_strcmp0(kind, "pipe") == 0)
	{
		*attr = A_BOLD;
		*pair = PAIR_ACCENT;
	}
	else if (g_strcmp0(kind, "string") == 0)
		*pair = PAIR_SUCCESS;
	else if (g_strcmp0(kind, "number") == 0 || g_strcmp0(kind, "duration") == 0)
		*pair = PAIR_WARNING;
	else if (g_strcmp0(kind, "function") == 0)
		*pair = PAIR_LINK;
	else if (g_strcmp0(kind, "error") == 0)
		*pair = PAIR_ERROR;
	else if (g_strcmp0(kind, "comment") == 0)
		*pair = PAIR_DIM;
}

/*
 * draw_editor:
 *
 * The query on one line, coloured as LQL: when it is wider than the
 * line, its end shows (where the typing is).
 */
static void
draw_editor(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               w
){
	g_autoptr(GPtrArray) spans = NULL;
	const gchar *text = self->ov_edit->str;
	glong chars = g_utf8_strlen(text, -1);
	glong skip = MAX(0, chars - (w - 2));
	const gchar *start = g_utf8_offset_to_pointer(text, skip);
	guint i;

	lattice_tui_fill(y, x, 1, w, PAIR_COMPOSER);
	lattice_tui_draw_text(y, x, w, start, A_NORMAL, PAIR_COMPOSER);
	spans = lattice_query_engine_highlight(lattice_app_get_query_engine(self->app), text);
	for (i = 0; i < spans->len; i++)
	{
		LatticeQuerySpan *span = g_ptr_array_index(spans, i);
		g_autofree gchar *piece = NULL;
		glong col;
		attr_t attr;
		gshort pair;

		if (text + span->offset < start || span->offset + span->length > strlen(text))
			continue;
		col = g_utf8_pointer_to_offset(start, text + span->offset);
		if (col >= w - 1)
			continue;
		piece = g_strndup(text + span->offset, span->length);
		span_style(span->kind, &attr, &pair);
		lattice_tui_draw_text(y, x + (gint)col, w - (gint)col - 1, piece, attr, pair);
	}
	/* the cursor: always at the end */
	lattice_tui_draw_text(y, x + (gint)MIN(chars - skip, w - 1), 1, "_", A_BLINK, PAIR_ACCENT);
}

/* Each column's width: the widest of its name and the rows shown, capped. */
static gint *
column_widths(
	LatticeQueryResult *result,
	guint               first,
	guint               last
){
	guint n = lattice_query_result_get_n_columns(result);
	gint *widths = g_new0(gint, MAX(n, 1));
	guint c;
	guint r;

	for (c = 0; c < n; c++)
	{
		widths[c] = lattice_tui_text_width(lattice_query_result_get_column_name(result, c));
		for (r = first; r < last; r++)
			widths[c] = MAX(widths[c], lattice_tui_text_width(lattice_query_result_get_cell(result, r, c)));
		widths[c] = MIN(widths[c], QUERY_COLUMN_MAX);
	}
	return widths;
}

/* One table line: the cells, padded and ellipsized to their widths. */
static void
draw_row(
	gint                y,
	gint                x,
	gint                w,
	LatticeQueryResult *result,
	const gint         *widths,
	gint                row,     /* -1: the header */
	attr_t              attr,
	gshort              pair
){
	guint n = lattice_query_result_get_n_columns(result);
	gint col = 0;
	guint c;

	for (c = 0; c < n && col < w; c++)
	{
		const gchar *text = row < 0 ? lattice_query_result_get_column_name(result, c)
		                            : lattice_query_result_get_cell(result, (guint)row, c);
		g_autofree gchar *cut = lattice_tui_ellipsize(text != NULL ? text : "", widths[c]);

		lattice_tui_draw_text(y, x + col, w - col, cut, attr, pair);
		col += widths[c] + 2;
	}
}

void
lattice_tui_query_draw(
	LatticeTuiBackend *self
){
	LatticeQueryResult *result;
	g_autofree gchar *status = NULL;
	g_autofree gint *widths = NULL;
	const gchar *error;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint body_top;
	gint body_h;
	gint selected;
	gint first;
	gint n;
	gint i;

	if (self->query == NULL)
		return;
	w = self->cols - 2;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Query");
	row = y + 2;

	/* the query, or the name it is being saved as */
	if (self->query_name != NULL)
	{
		g_autofree gchar *line = g_strdup_printf(self->query_folder ? "Smart folder name: %s_" : "Save as: %s_",
		                                         self->query_name->str);

		lattice_tui_fill(row, x + 2, 1, w - 4, PAIR_COMPOSER);
		lattice_tui_draw_text(row, x + 2, w - 4, line, A_BOLD, PAIR_COMPOSER);
	}
	else
		draw_editor(self, row, x + 2, w - 4);
	row += 1;
	status = self->ov_status != NULL ? g_strdup(self->ov_status) : lattice_query_pane_get_status(self->query);
	lattice_tui_draw_text(row, x + 2, w - 4, status, A_NORMAL, PAIR_POPUP_DIM);
	row += 2;

	/* an error: liblattice's lines (the query, a caret under the place) */
	error = lattice_query_pane_get_error(self->query);
	if (error != NULL)
	{
		g_auto(GStrv) lines = g_strsplit(error, "\n", 6);

		for (i = 0; lines[i] != NULL && row < y + h - 2; i++, row++)
			lattice_tui_draw_text(row, x + 2, w - 4, lines[i], i == 0 ? A_BOLD : A_NORMAL, PAIR_ERROR);
		row++;
	}

	result = lattice_query_pane_get_result(self->query);
	if (result == NULL)
	{
		lattice_tui_draw_text(row, x + 2, w - 4, "Words (from:alice in:room has:image since:7d -word), or LQL:",
		                      A_NORMAL, PAIR_POPUP);
		lattice_tui_draw_text(row + 1, x + 4, w - 6, "attachments | filter kind == \"image\" | sort size DESC",
		                      A_NORMAL, PAIR_POPUP_DIM);
		lattice_tui_draw_text(row + 2, x + 4, w - 6,
		                      "messages | summarize n = count(), by: {sender_name} | sort n DESC | chart hbar",
		                      A_NORMAL, PAIR_POPUP_DIM);
		return;
	}

	/* the chart, as text bars, above the table */
	{
		g_autofree gchar *chart = lattice_query_result_render_chart_text(result, (guint)(w - 4),
		                                                                  (guint)MAX(3, (h - 10) / 2));

		if (chart != NULL)
		{
			g_auto(GStrv) lines = g_strsplit(chart, "\n", -1);

			for (i = 0; lines[i] != NULL && *lines[i] != '\0' && row < y + h - 6; i++, row++)
				lattice_tui_draw_text(row, x + 2, w - 4, lines[i], A_NORMAL, PAIR_ACCENT);
			row++;
		}
	}

	/* the table: header, then the rows around the selection */
	n = (gint)lattice_query_result_get_n_rows(result);
	body_top = row + 1;
	body_h = MAX(1, y + h - 2 - body_top);
	selected = lattice_query_pane_get_selected(self->query);
	first = CLAMP(selected - body_h / 2, 0, MAX(0, n - body_h));
	widths = column_widths(result, (guint)first, (guint)MIN(n, first + body_h));
	draw_row(row, x + 2, w - 4, result, widths, -1, A_BOLD | A_UNDERLINE, PAIR_POPUP);
	for (i = first; i < n && body_top + (i - first) < y + h - 2; i++)
	{
		gboolean sel = i == selected;

		lattice_tui_fill(body_top + (i - first), x + 1, 1, w - 2, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		draw_row(body_top + (i - first), x + 2, w - 4, result, widths, i, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "Enter run/jump \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 select \xc2\xb7 ^P/^N history \xc2\xb7 Tab complete "
	                      "\xc2\xb7 ^S save \xc2\xb7 ^C^F folder \xc2\xb7 ^G stop \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* Tab: the first completion at the end of the query. */
static void
complete(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) found = NULL;
	g_autofree gchar *applied = NULL;

	found = lattice_query_engine_complete(lattice_app_get_query_engine(self->app), self->ov_edit->str,
	                                      (guint)self->ov_edit->len);
	if (found->len == 0)
		return;
	applied = lattice_query_completion_apply(g_ptr_array_index(found, 0), self->ov_edit->str, NULL);
	g_string_assign(self->ov_edit, applied);
	lattice_query_pane_set_text(self->query, applied);
}

/* Enter: run what changed; on the result of this very text, jump. */
static void
enter(
	LatticeTuiBackend *self
){
	LatticeQueryResult *result = lattice_query_pane_get_result(self->query);
	gint selected = lattice_query_pane_get_selected(self->query);

	if (result != NULL && selected >= 0 && g_strcmp0(self->query_ran, self->ov_edit->str) == 0 &&
	    lattice_query_pane_get_state(self->query) == LATTICE_QUERY_PANE_DONE)
	{
		const gchar *room_id = lattice_query_result_get_row_room_id(result, (guint)selected);
		const gchar *event_id = lattice_query_result_get_row_event_id(result, (guint)selected);
		gint ts = lattice_query_result_find_column(result, "ts");
		gdouble seconds = 0;

		if (room_id != NULL && event_id != NULL)
		{
			if (ts >= 0)
				lattice_query_result_get_number(result, (guint)selected, (guint)ts, &seconds);
			lattice_tui_query_jump(self, room_id, event_id, (gint64)(seconds * 1000));
			return;
		}
	}
	g_free(self->query_ran);
	self->query_ran = g_strdup(self->ov_edit->str);
	lattice_query_pane_run(self->query);
}

/* The "save as" line's keys. */
static gboolean
save_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(GError) error = NULL;

	if (!function_key && ch == 27)
	{
		g_string_free(self->query_name, TRUE);
		self->query_name = NULL;
	}
	else if (((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'))) &&
	         self->query_folder)
	{
		/* C-c C-f: a smart folder of this query, in the room list */
		LatticeSmartFolder *folder = lattice_smart_folders_add(lattice_app_get_smart_folders(self->app),
		                                                       self->query_name->str, self->ov_edit->str, &error);

		g_free(self->ov_status);
		self->ov_status = folder != NULL
		                  ? g_strdup_printf("Smart folder \xe2\x80\x9c%s\xe2\x80\x9d added to the room list",
		                                    lattice_smart_folder_get_name(folder))
		                  : g_strdup(error->message);
		g_string_free(self->query_name, TRUE);
		self->query_name = NULL;
	}
	else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
	{
		g_free(self->ov_status);
		self->ov_status = lattice_query_pane_save(self->query, self->query_name->str, &error)
		                  ? g_strdup("Saved (search.saved): SPC s h or M-x saved-queries lists it")
		                  : g_strdup(error->message);
		g_string_free(self->query_name, TRUE);
		self->query_name = NULL;
	}
	else
		lattice_tui_field_key(self->query_name, ch, function_key, 128);
	lattice_tui_queue_redraw(self);
	return TRUE;
}

gboolean
lattice_tui_query_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	if (self->query == NULL)
		return FALSE;
	if (self->query_name != NULL)
		return save_key(self, ch, function_key);
	g_clear_pointer(&self->ov_status, g_free);
	/* C-c C-f (or C-c f): save as a smart folder, the query checked first */
	if (self->query_prefix)
	{
		self->query_prefix = FALSE;
		if (!function_key && (ch == 6 || ch == 'f'))
		{
			g_autoptr(GError) error = NULL;

			if (lattice_smart_folders_check_query(lattice_app_get_smart_folders(self->app), self->ov_edit->str,
			                                      &error))
			{
				self->query_name = g_string_new(NULL);
				self->query_folder = TRUE;
			}
			else
				self->ov_status = g_strdup(error->message);
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
	}
	if (!function_key && ch == 3)   /* Ctrl+C */
	{
		self->query_prefix = TRUE;
		self->ov_status = g_strdup("C-c-  (C-f: save as a smart folder)");
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (!function_key && ch == 27 && !alt)
	{
		lattice_query_pane_cancel(self->query);
		lattice_tui_overlay_close(self);
	}
	else if (!function_key && ch == 7)   /* Ctrl+G */
		lattice_query_pane_cancel(self->query);
	else if ((function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n')))
		enter(self);
	else if (function_key && ch == KEY_DOWN)
		lattice_query_pane_move_selection(self->query, 1);
	else if (function_key && ch == KEY_UP)
		lattice_query_pane_move_selection(self->query, -1);
	else if (function_key && ch == KEY_NPAGE)
		lattice_query_pane_move_selection(self->query, MAX(1, self->rows / 2));
	else if (function_key && ch == KEY_PPAGE)
		lattice_query_pane_move_selection(self->query, -MAX(1, self->rows / 2));
	else if ((!function_key && ch == 16) || (alt && ch == 'p'))   /* Ctrl+P, Alt+P */
	{
		if (lattice_query_pane_history_previous(self->query))
			g_string_assign(self->ov_edit, lattice_query_pane_get_text(self->query));
	}
	else if ((!function_key && ch == 14) || (alt && ch == 'n'))   /* Ctrl+N, Alt+N */
	{
		if (lattice_query_pane_history_next(self->query))
			g_string_assign(self->ov_edit, lattice_query_pane_get_text(self->query));
	}
	else if (!function_key && ch == '\t')
		complete(self);
	else if (!function_key && ch == 19)   /* Ctrl+S */
	{
		self->query_name = g_string_new(NULL);
		self->query_folder = FALSE;
	}
	else if (!alt)
	{
		lattice_tui_field_key(self->ov_edit, ch, function_key, 16 * 1024);
		lattice_query_pane_set_text(self->query, self->ov_edit->str);
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
