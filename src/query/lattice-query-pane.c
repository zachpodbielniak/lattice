/* lattice-query-pane.c - the query pane's state, shared by every frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The query pane is an editor for one LQL query and the table it gives.
 * This model holds everything about it that is not pixels, so the GTK
 * pane and the terminal one behave alike:
 *
 *   text       the query being edited
 *   state      idle, running, done or error, with the result or error
 *   selected   the highlighted row (RET jumps to it when it is a message)
 *   history    M-p / M-n step through past queries (the engine's)
 *   save       C-c C-s keeps the query in search.saved
 *
 * Running a query cancels the one before; a query that ran is added to
 * the history.  ::changed says something to redraw changed.
 */

#include "lattice.h"

#include <string.h>

struct _LatticeQueryPane
{
	GObject               parent_instance;

	LatticeQueryEngine   *engine;
	gchar                *text;
	LatticeQueryPaneState state;
	LatticeQueryResult   *result;
	gchar                *error;
	gint                  selected;
	GCancellable         *cancel;
	gint                  history_pos;   /* -1: editing, not browsing */
	gchar                *history_saved; /* the text before browsing */
};

G_DEFINE_FINAL_TYPE(LatticeQueryPane, lattice_query_pane, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

GType
lattice_query_pane_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_QUERY_PANE_IDLE, "LATTICE_QUERY_PANE_IDLE", "idle" },
		{ LATTICE_QUERY_PANE_RUNNING, "LATTICE_QUERY_PANE_RUNNING", "running" },
		{ LATTICE_QUERY_PANE_DONE, "LATTICE_QUERY_PANE_DONE", "done" },
		{ LATTICE_QUERY_PANE_ERROR, "LATTICE_QUERY_PANE_ERROR", "error" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeQueryPaneState"), values));
	return type_id;
}

static void
changed(
	LatticeQueryPane *self
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static void
lattice_query_pane_dispose(
	GObject *object
){
	LatticeQueryPane *self = LATTICE_QUERY_PANE(object);

	if (self->cancel != NULL)
		g_cancellable_cancel(self->cancel);
	g_clear_object(&self->cancel);
	g_clear_object(&self->result);
	g_clear_object(&self->engine);
	G_OBJECT_CLASS(lattice_query_pane_parent_class)->dispose(object);
}

static void
lattice_query_pane_finalize(
	GObject *object
){
	LatticeQueryPane *self = LATTICE_QUERY_PANE(object);

	g_free(self->text);
	g_free(self->error);
	g_free(self->history_saved);
	G_OBJECT_CLASS(lattice_query_pane_parent_class)->finalize(object);
}

static void
lattice_query_pane_class_init(
	LatticeQueryPaneClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_query_pane_dispose;
	object_class->finalize = lattice_query_pane_finalize;

	/**
	 * LatticeQueryPane::changed:
	 * @self: the pane
	 *
	 * The text, state, result, error or selection changed.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_query_pane_init(
	LatticeQueryPane *self
){
	self->text = g_strdup("");
	self->selected = -1;
	self->history_pos = -1;
}

/**
 * lattice_query_pane_new:
 * @engine: the engine queries run in
 *
 * Returns: (transfer full): an empty pane
 */
LatticeQueryPane *
lattice_query_pane_new(
	LatticeQueryEngine *engine
){
	LatticeQueryPane *self;

	g_return_val_if_fail(LATTICE_IS_QUERY_ENGINE(engine), NULL);
	self = g_object_new(LATTICE_TYPE_QUERY_PANE, NULL);
	self->engine = g_object_ref(engine);
	return self;
}

/**
 * lattice_query_pane_get_text:
 * @self: a #LatticeQueryPane
 *
 * Returns: (transfer none): the query being edited
 */
const gchar *
lattice_query_pane_get_text(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), NULL);
	return self->text;
}

/**
 * lattice_query_pane_set_text:
 * @self: a #LatticeQueryPane
 * @text: (nullable): the query
 *
 * Sets the query (typing, or a saved query); history browsing ends.
 */
void
lattice_query_pane_set_text(
	LatticeQueryPane *self,
	const gchar      *text
){
	g_return_if_fail(LATTICE_IS_QUERY_PANE(self));
	if (g_strcmp0(self->text, text != NULL ? text : "") == 0)
		return;
	g_free(self->text);
	self->text = g_strdup(text != NULL ? text : "");
	self->history_pos = -1;
	g_clear_pointer(&self->history_saved, g_free);
	changed(self);
}

static void
on_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeQueryPane) self = user_data;
	g_autoptr(LatticeQueryResult) answer = NULL;
	g_autoptr(GError) error = NULL;

	answer = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;   /* a newer run (or the pane's end) took over */
	g_clear_object(&self->cancel);
	g_clear_object(&self->result);
	g_clear_pointer(&self->error, g_free);
	if (answer == NULL)
	{
		self->state = LATTICE_QUERY_PANE_ERROR;
		self->error = g_strdup(error->message);
		self->selected = -1;
	}
	else
	{
		self->state = LATTICE_QUERY_PANE_DONE;
		self->result = g_steal_pointer(&answer);
		self->selected = lattice_query_result_get_n_rows(self->result) > 0 ? 0 : -1;
	}
	changed(self);
}

/**
 * lattice_query_pane_run:
 * @self: a #LatticeQueryPane
 *
 * Runs the query (quick-search words become a query first, see
 * lattice_query_quick_to_lql()), cancelling one still running, and adds
 * it to the history.
 */
void
lattice_query_pane_run(
	LatticeQueryPane *self
){
	g_autofree gchar *query = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail(LATTICE_IS_QUERY_PANE(self));
	lattice_query_pane_cancel(self);
	if (*g_strstrip(self->text) == '\0')
		return;
	query = lattice_query_quick_to_lql(self->text, NULL, &error);
	if (query == NULL)
	{
		self->state = LATTICE_QUERY_PANE_ERROR;
		g_free(self->error);
		self->error = g_strdup(error->message);
		changed(self);
		return;
	}
	lattice_query_engine_add_history(self->engine, self->text);
	self->history_pos = -1;
	self->state = LATTICE_QUERY_PANE_RUNNING;
	self->cancel = g_cancellable_new();
	changed(self);
	lattice_query_engine_run_async(self->engine, query, self->cancel, on_run, g_object_ref(self));
}

/**
 * lattice_query_pane_cancel:
 * @self: a #LatticeQueryPane
 *
 * Stops a running query (C-g); the last result stays.
 */
void
lattice_query_pane_cancel(
	LatticeQueryPane *self
){
	g_return_if_fail(LATTICE_IS_QUERY_PANE(self));
	if (self->cancel == NULL)
		return;
	g_cancellable_cancel(self->cancel);
	g_clear_object(&self->cancel);
	self->state = self->result != NULL ? LATTICE_QUERY_PANE_DONE : LATTICE_QUERY_PANE_IDLE;
	changed(self);
}

/**
 * lattice_query_pane_get_state:
 * @self: a #LatticeQueryPane
 *
 * Returns: what the pane shows
 */
LatticeQueryPaneState
lattice_query_pane_get_state(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), LATTICE_QUERY_PANE_IDLE);
	return self->state;
}

/**
 * lattice_query_pane_get_result:
 * @self: a #LatticeQueryPane
 *
 * Returns: (transfer none) (nullable): the last result (it stays while
 *   a new query runs, and after an error)
 */
LatticeQueryResult *
lattice_query_pane_get_result(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), NULL);
	return self->result;
}

/**
 * lattice_query_pane_get_error:
 * @self: a #LatticeQueryPane
 *
 * Returns: (transfer none) (nullable): why the query failed: liblql's
 *   message, which may span lines (the query, then a caret under the
 *   problem); a frontend shows it in a monospace font
 */
const gchar *
lattice_query_pane_get_error(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), NULL);
	return self->state == LATTICE_QUERY_PANE_ERROR ? self->error : NULL;
}

/**
 * lattice_query_pane_get_status:
 * @self: a #LatticeQueryPane
 *
 * Returns: (transfer full): one line for the status bar: "running…",
 *   "12 rows · 4 ms", the error's first line, or the keys
 */
gchar *
lattice_query_pane_get_status(
	LatticeQueryPane *self
){
	guint rows;

	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), NULL);
	switch (self->state)
	{
	case LATTICE_QUERY_PANE_RUNNING:
		return g_strdup("running\xe2\x80\xa6 (C-g stops)");
	case LATTICE_QUERY_PANE_ERROR:
	{
		g_auto(GStrv) lines = g_strsplit(self->error != NULL ? self->error : "failed", "\n", 2);

		return g_strdup(lines[0]);
	}
	case LATTICE_QUERY_PANE_DONE:
		rows = lattice_query_result_get_n_rows(self->result);
		return g_strdup_printf("%u row%s \xc2\xb7 %" G_GINT64_FORMAT " ms%s%s", rows, rows == 1 ? "" : "s",
		                       lattice_query_result_get_elapsed_ms(self->result),
		                       lattice_query_result_get_warning(self->result) != NULL ? " \xc2\xb7 " : "",
		                       lattice_query_result_get_warning(self->result) != NULL
		                       ? lattice_query_result_get_warning(self->result) : "");
	case LATTICE_QUERY_PANE_IDLE:
	default:
		return g_strdup("RET runs \xc2\xb7 M-p/M-n history \xc2\xb7 C-c C-s saves \xc2\xb7 words or LQL");
	}
}

/**
 * lattice_query_pane_get_selected:
 * @self: a #LatticeQueryPane
 *
 * Returns: the selected row, or -1
 */
gint
lattice_query_pane_get_selected(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), -1);
	return self->selected;
}

/**
 * lattice_query_pane_set_selected:
 * @self: a #LatticeQueryPane
 * @row: a row, or -1 (kept within the result)
 *
 * Selects a row.
 */
void
lattice_query_pane_set_selected(
	LatticeQueryPane *self,
	gint              row
){
	gint n;

	g_return_if_fail(LATTICE_IS_QUERY_PANE(self));
	n = self->result != NULL ? (gint)lattice_query_result_get_n_rows(self->result) : 0;
	row = n == 0 ? -1 : CLAMP(row, 0, n - 1);
	if (row == self->selected)
		return;
	self->selected = row;
	changed(self);
}

/**
 * lattice_query_pane_move_selection:
 * @self: a #LatticeQueryPane
 * @delta: rows down (negative: up)
 *
 * Moves the selection, staying within the result.
 */
void
lattice_query_pane_move_selection(
	LatticeQueryPane *self,
	gint              delta
){
	g_return_if_fail(LATTICE_IS_QUERY_PANE(self));
	lattice_query_pane_set_selected(self, MAX(self->selected, 0) + delta);
}

/* Steps @step through the history (1: older); FALSE at either end. */
static gboolean
history_step(
	LatticeQueryPane *self,
	gint              step
){
	g_auto(GStrv) history = NULL;
	gint next;
	gint n;

	history = lattice_query_engine_get_history(self->engine);
	n = (gint)g_strv_length(history);
	next = self->history_pos + step;
	if (next >= n || next < -1)
		return FALSE;
	if (self->history_pos == -1)
	{
		g_free(self->history_saved);
		self->history_saved = g_strdup(self->text);
	}
	self->history_pos = next;
	g_free(self->text);
	self->text = g_strdup(next == -1 ? (self->history_saved != NULL ? self->history_saved : "") : history[next]);
	changed(self);
	return TRUE;
}

/**
 * lattice_query_pane_history_previous:
 * @self: a #LatticeQueryPane
 *
 * M-p: the query before (older); the text being edited comes back after
 * the newest.
 *
 * Returns: whether the text changed
 */
gboolean
lattice_query_pane_history_previous(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), FALSE);
	return history_step(self, 1);
}

/**
 * lattice_query_pane_history_next:
 * @self: a #LatticeQueryPane
 *
 * M-n: the query after (newer).
 *
 * Returns: whether the text changed
 */
gboolean
lattice_query_pane_history_next(
	LatticeQueryPane *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), FALSE);
	return history_step(self, -1);
}

/**
 * lattice_query_pane_save:
 * @self: a #LatticeQueryPane
 * @name: the name to save it under
 * @error: return location for a #GError
 *
 * Saves the query in search.saved (lattice_query_engine_save()).
 *
 * Returns: whether it was saved
 */
gboolean
lattice_query_pane_save(
	LatticeQueryPane *self,
	const gchar      *name,
	GError          **error
){
	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), FALSE);
	return lattice_query_engine_save(self->engine, name, self->text, error);
}

/**
 * lattice_query_pane_copy_row:
 * @self: a #LatticeQueryPane
 * @row: a row
 *
 * Returns: (transfer full) (nullable): the row's cells, tab-separated,
 *   for the clipboard
 */
gchar *
lattice_query_pane_copy_row(
	LatticeQueryPane *self,
	gint              row
){
	GString *out;
	guint c;

	g_return_val_if_fail(LATTICE_IS_QUERY_PANE(self), NULL);
	if (self->result == NULL || row < 0 || (guint)row >= lattice_query_result_get_n_rows(self->result))
		return NULL;
	out = g_string_new(NULL);
	for (c = 0; c < lattice_query_result_get_n_columns(self->result); c++)
		g_string_append_printf(out, "%s%s", c > 0 ? "\t" : "",
		                       lattice_query_result_get_cell(self->result, (guint)row, c));
	return g_string_free(out, FALSE);
}
