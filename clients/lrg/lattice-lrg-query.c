/* lattice-lrg-query.c - the query pane
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Search words or LQL, coloured as they are typed; what was found as a
 * table, and as a chart when the query asks for one.  A message found is
 * jumped to.  A query can be kept under a name, as a smart folder in the
 * room list, or on the dashboard.
 *
 * LatticeQueryPane (liblattice) runs it, off the main loop, and refuses a
 * locked client.  Cells are what people wrote: plain text, never more.
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* The most rows of a result that are listed; the status line has the number found. */
#define ROWS_MAX (1000)

typedef struct
{
	LatticeLrgForm    *form;          /* the owner; not counted */
	LatticeQueryPane  *pane;
	gulong             changed_id;
	guint              soon;
	LatticeWidgetData *chart;         /* of the result shown */
	LatticeQueryResult *charted;      /* which result that was */
} Query;

static void
query_free(
	gpointer data
){
	Query *q = data;

	g_clear_handle_id(&q->soon, g_source_remove);
	g_clear_signal_handler(&q->changed_id, q->pane);
	lattice_query_pane_cancel(q->pane);
	g_clear_object(&q->chart);
	g_clear_object(&q->charted);
	g_object_unref(q->pane);
	g_free(q);
}

static gboolean
on_soon(
	gpointer user_data
){
	Query *q = user_data;

	q->soon = 0;
	lattice_lrg_form_update(q->form);
	return G_SOURCE_REMOVE;
}

static void
on_changed(
	LatticeQueryPane *pane,
	gpointer          user_data
){
	Query *q = user_data;

	(void)pane;
	if (q->soon == 0)
		q->soon = g_idle_add(on_soon, q);
}

/* How wide the columns are: by what is in them, a long one never at the others' cost. */
static void
weigh(
	LatticeLrgForm     *form,
	LatticeQueryResult *result
){
	guint n = lattice_query_result_get_n_columns(result);
	guint rows = MIN(lattice_query_result_get_n_rows(result), 50);
	gdouble all = 0.0;
	guint c;
	guint i;

	g_array_set_size(form->weights, 0);
	for (c = 0; c < n; c++)
	{
		gdouble w = (gdouble)g_utf8_strlen(lattice_query_result_get_column_name(result, c), -1);

		for (i = 0; i < rows; i++)
		{
			const gchar *cell = lattice_query_result_get_cell(result, i, c);

			if (cell != NULL)
				w = MAX(w, (gdouble)g_utf8_strlen(cell, 200));
		}
		w = CLAMP(w, 5.0, 60.0);
		all += w;
		g_array_append_val(form->weights, w);
	}
	for (c = 0; c < n; c++)
		g_array_index(form->weights, gdouble, c) /= all;
}

static void
query_fill(
	LatticeLrgForm *form
){
	Query *q = form->data;
	LatticeQueryResult *result = lattice_query_pane_get_result(q->pane);
	const gchar *error = lattice_query_pane_get_error(q->pane);
	g_autofree gchar *status = lattice_query_pane_get_status(q->pane);
	LatticeLrgFormRow *row;
	guint i;
	guint c;

	lattice_lrg_form_section(form, "query", "Query");
	lattice_lrg_form_section(form, "keep", "Keep it");
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "query", "query", "Search your history",
	                           "Words, from:alice in:room has:image since:7d, or LQL: attachments | filter kind == \"image\" | sort size "
	                           "DESC. Enter runs it, Shift+Enter is a new line, Tab completes, Alt+P has the one before.",
	                           lattice_query_pane_get_text(q->pane));
	row->lines = 2;
	lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, "query", NULL, error != NULL ? error : status, NULL)->mono = error != NULL;
	if (q->charted != result)
	{
		g_clear_object(&q->chart);
		g_set_object(&q->charted, result);
		if (result != NULL && lattice_query_result_get_chart_kind(result) != NULL)
			q->chart = lattice_widget_data_new_from_query_result(result, "chart");
	}
	if (q->chart != NULL)
	{
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, "query", "chart", NULL, NULL);
		row->height = lattice_lrg_chart_height(q->chart) + 16.0;
	}
	if (result != NULL && lattice_query_result_get_n_columns(result) > 0 && lattice_query_result_get_n_rows(result) > 0)
	{
		guint n = lattice_query_result_get_n_columns(result);

		weigh(form, result);
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, "query", "columns", NULL, NULL);
		row->height = 30.0;
		for (i = 0; i < MIN(lattice_query_result_get_n_rows(result), ROWS_MAX); i++)
		{
			g_autofree gchar *id = g_strdup_printf("row:%u", i);

			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, "query", id, NULL, NULL);
			row->cells = g_new0(gchar *, n + 1);
			for (c = 0; c < n; c++)
			{
				const gchar *cell = lattice_query_result_get_cell(result, i, c);

				row->cells[c] = g_strdelimit(g_strdup(cell != NULL ? cell : ""), "\n\r\t", ' ');
			}
		}
	}

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "keep", "save", "Save it as", "M-x saved-queries lists them.", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, "keep", "folder", "Make it a smart folder",
	                           "It shows in the room list with its new matches, on every device.", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "keep", "pin", "Put it on the dashboard", NULL, "Pin");
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, "keep", "csv", "Copy what was found", "With commas between: CSV.",
	                     "Copy")->enabled = result != NULL && lattice_query_result_get_n_rows(result) > 0;
}

static void
query_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	Query *q = form->data;
	LatticeQueryResult *result = lattice_query_pane_get_result(q->pane);

	if (strcmp(id, "chart") == 0 && q->chart != NULL)
		lattice_lrg_paint_chart(self, list, q->chart, x, y + 8.0f, width, lattice_lrg_chart_height(q->chart));
	else if (strcmp(id, "columns") == 0 && result != NULL && form->weights->len > 0)
	{
		guint n = lattice_query_result_get_n_columns(result);
		g_auto(GStrv) names = g_new0(gchar *, n + 1);
		GrlColor hot = lattice_lrg_color(self->palette.highlight, 1.0);
		GrlColor line = lattice_lrg_color(self->palette.dim, 0.35);
		guint i;

		for (i = 0; i < n; i++)
			names[i] = g_strdup(lattice_query_result_get_column_name(result, i));
		lattice_lrg_form_paint_cells(form, list, names, x, y + 6.0f, width, 12.5f, LRG_FACE_BOLD, &hot);
		lrg_paint_list_rect(list, x, y + 28.0f, width, 1.0f, 0.0f, &line);
	}
}

/* The colours of LQL, from the theme. */
static void
query_style(
	LatticeLrgForm *form,
	const gchar    *id,
	LrgTextLayout  *layout
){
	LatticeLrgBackend *self = form->self;
	const LatticeLrgPalette *p = &self->palette;
	const gchar *text = lrg_text_layout_get_text(layout);
	gsize length = strlen(text);
	g_autoptr(GPtrArray) spans = NULL;
	guint i;

	(void)id;
	if (self->app == NULL)
		return;
	spans = lattice_query_engine_highlight(lattice_app_get_query_engine(self->app), text);
	for (i = 0; i < spans->len; i++)
	{
		const LatticeQuerySpan *span = g_ptr_array_index(spans, i);
		const gchar *kind = span->kind;
		LatticeLrgRgb rgb = p->text;
		GrlColor c;

		if (span->offset + span->length > length)
			continue;
		if (g_strcmp0(kind, "command") == 0 || g_strcmp0(kind, "pipe") == 0 || g_strcmp0(kind, "source") == 0)
			rgb = p->highlight;
		else if (g_strcmp0(kind, "string") == 0)
			rgb = p->success;
		else if (g_strcmp0(kind, "number") == 0 || g_strcmp0(kind, "duration") == 0 || g_strcmp0(kind, "constant") == 0)
			rgb = p->warning;
		else if (g_strcmp0(kind, "comment") == 0)
			rgb = p->dim;
		else if (g_strcmp0(kind, "error") == 0)
			rgb = p->error;
		else
			continue;
		c = lattice_lrg_color(rgb, 1.0);
		lrg_text_layout_add_span(layout, span->offset, span->offset + span->length, g_strcmp0(kind, "error") == 0
		                         ? LRG_TEXT_LAYOUT_STYLE_UNDERLINE : LRG_TEXT_LAYOUT_STYLE_NONE, &c, NULL, 1.0f, NULL);
	}
}

static void
query_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeLrgBackend *self = form->self;
	Query *q = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "query") == 0)
	{
		lattice_query_pane_set_text(q->pane, value);
		if (*value != '\0')
			lattice_query_pane_run(q->pane);
	}
	else if (strcmp(id, "save") == 0 && *value != '\0')
		lattice_lrg_form_say(form, lattice_query_pane_save(q->pane, value, &error) ? "Saved: M-x saved-queries lists it" : error->message);
	else if (strcmp(id, "folder") == 0 && *value != '\0')
	{
		LatticeSmartFolders *folders = lattice_app_get_smart_folders(self->app);

		lattice_lrg_form_say(form, lattice_smart_folders_check_query(folders, lattice_query_pane_get_text(q->pane), &error) &&
		                           lattice_smart_folders_add(folders, value, lattice_query_pane_get_text(q->pane), &error) != NULL
		                     ? "It is in the room list" : error->message);
	}
	lattice_lrg_form_update(form);
}

/* Runs a result's row: its message, when it is one. */
static void
query_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Query *q = form->data;
	LatticeQueryResult *result = lattice_query_pane_get_result(q->pane);
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "pin") == 0)
		lattice_lrg_form_say(form, lattice_dashboard_pin_query(lattice_app_get_dashboard(self->app), lattice_query_pane_get_text(q->pane),
		                                                       NULL, &error) != NULL ? "It is on the dashboard" : error->message);
	else if (strcmp(id, "csv") == 0 && result != NULL)
	{
		g_autofree gchar *csv = lattice_query_result_to_csv(result);

		g_signal_emit_by_name(self->commands, "copy-text", csv);
		lattice_lrg_form_say(form, "Copied");
	}
	else if (g_str_has_prefix(id, "row:") && result != NULL)
	{
		guint row = (guint)g_ascii_strtoull(id + 4, NULL, 10);
		g_autofree gchar *room = g_strdup(lattice_query_result_get_row_room_id(result, row));
		g_autofree gchar *event = g_strdup(lattice_query_result_get_row_event_id(result, row));

		if (room == NULL)
		{
			lattice_lrg_form_say(form, "This row is not about one message");
			return;
		}
		lattice_lrg_close_forms(self);
		if (event != NULL)
			lattice_lrg_reveal_event(self, room, event);
		else
			lattice_lrg_open_room(self, room);
	}
}

/* Completes what is before the caret. */
static void
complete(
	LatticeLrgForm *form
){
	LrgTextArea *area = form->self->form_area;
	const gchar *text = lrg_text_area_get_text(area);
	guint cursor = (guint)lrg_text_area_get_cursor(area);
	g_autoptr(GPtrArray) found = lattice_query_engine_complete(lattice_app_get_query_engine(form->self->app), text, cursor);
	g_autofree gchar *done = NULL;

	if (found->len == 0)
		return;
	done = lattice_query_completion_apply(g_ptr_array_index(found, 0), text, &cursor);
	lrg_text_area_set_text(area, done);
	lrg_text_area_set_cursor(area, cursor);
}

static gboolean
query_key(
	LatticeLrgForm *form,
	const gchar    *key
){
	LatticeLrgBackend *self = form->self;
	Query *q = form->data;
	gboolean typing = lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->form_area);

	if (typing && strcmp(key, "TAB") == 0)
		complete(form);
	else if (strcmp(key, "M-p") == 0 || strcmp(key, "M-n") == 0)
	{
		(void)(strcmp(key, "M-p") == 0 ? lattice_query_pane_history_previous(q->pane) : lattice_query_pane_history_next(q->pane));
		if (typing)
			lrg_text_area_set_text(self->form_area, lattice_query_pane_get_text(q->pane));
		lattice_lrg_form_update(form);
	}
	else if (!typing && strcmp(key, "y") == 0 && form->selected != NULL && g_str_has_prefix(form->selected, "row:"))
	{
		g_autofree gchar *row = lattice_query_pane_copy_row(q->pane, atoi(form->selected + 4));

		if (row != NULL)
			g_signal_emit_by_name(self->commands, "copy-text", row);
		lattice_lrg_form_say(form, "The row was copied");
	}
	else
		return FALSE;
	return TRUE;
}

static const LatticeLrgFormFuncs query_funcs = {
	.name = "query", .fill = query_fill, .set = query_set, .act = query_act, .draw = query_draw, .key = query_key, .style = query_style
};

static void
open_query(
	LatticeLrgBackend *self,
	const gchar       *query,
	gboolean           run
){
	Query *q = g_new0(Query, 1);
	LatticeLrgForm *form;

	q->pane = lattice_query_pane_new(lattice_app_get_query_engine(self->app));
	if (query != NULL)
		lattice_query_pane_set_text(q->pane, query);
	form = lattice_lrg_open_form(self, &query_funcs, "Query", q, query_free);
	if (form == NULL)
		return;
	q->form = form;
	q->changed_id = g_signal_connect(q->pane, "changed", G_CALLBACK(on_changed), q);
	if (run)
		lattice_query_pane_run(q->pane);
	else
		lattice_lrg_form_edit(form, "query");
}

/* @query: run at once, or NULL for an empty one to type into */
void
lattice_lrg_open_query(
	LatticeLrgBackend *self,
	const gchar       *query
){
	open_query(self, query, query != NULL && *query != '\0');
}

/* One that a model wrote: the user reads it first, and runs it with Enter. */
void
lattice_lrg_show_query(
	LatticeLrgBackend *self,
	const gchar       *query
){
	open_query(self, query, FALSE);
}
