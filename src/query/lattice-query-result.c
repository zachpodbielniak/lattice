/* lattice-query-result.c - the answer to a search query, as a table
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeQueryResult is the toolkit-free form of an LQL result table:
 * every cell already formatted for display (timestamps in local time,
 * NULL as an empty string), plus what frontends need around it: which
 * message a row is (to jump to it), a warning when the search was cut
 * short, the time it took, and the chart the query asked for.  Frontends
 * never see liblql's types (it is linked into liblattice privately).
 */

#include "lattice.h"
#include "query/lattice-query-private.h"
#include "ipc/lattice-ipc-private.h"

#include <string.h>
#include <math.h>
#include <json-glib/json-glib.h>

struct _LatticeQueryResult
{
	GObject    parent_instance;

	GPtrArray *names;      /* column names */
	GPtrArray *types;      /* column type names ("string", "timestamp", ...) */
	GPtrArray *cells;      /* rows x columns, display text, row-major */
	GArray    *numbers;    /* rows x columns, gdouble (NAN: not a number) */
	GArray    *nulls;      /* rows x columns, gboolean: the value was NULL */
	GPtrArray *room_ids;   /* per row, or NULL entries */
	GPtrArray *event_ids;  /* per row, or NULL entries */
	gchar     *warning;
	gint64     elapsed_ms;
	gchar     *chart_kind;
	gchar     *chart_x;
	GStrv      chart_y;
};

G_DEFINE_FINAL_TYPE(LatticeQueryResult, lattice_query_result, G_TYPE_OBJECT)

static void
lattice_query_result_finalize(
	GObject *object
){
	LatticeQueryResult *self = LATTICE_QUERY_RESULT(object);

	g_ptr_array_unref(self->names);
	g_ptr_array_unref(self->types);
	g_ptr_array_unref(self->cells);
	g_array_unref(self->numbers);
	g_array_unref(self->nulls);
	g_ptr_array_unref(self->room_ids);
	g_ptr_array_unref(self->event_ids);
	g_free(self->warning);
	g_free(self->chart_kind);
	g_free(self->chart_x);
	g_strfreev(self->chart_y);
	G_OBJECT_CLASS(lattice_query_result_parent_class)->finalize(object);
}

static void
lattice_query_result_class_init(
	LatticeQueryResultClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_query_result_finalize;
}

static void
lattice_query_result_init(
	LatticeQueryResult *self
){
	self->names = g_ptr_array_new_with_free_func(g_free);
	self->types = g_ptr_array_new_with_free_func(g_free);
	self->cells = g_ptr_array_new_with_free_func(g_free);
	self->numbers = g_array_new(FALSE, FALSE, sizeof(gdouble));
	self->nulls = g_array_new(FALSE, FALSE, sizeof(gboolean));
	self->room_ids = g_ptr_array_new_with_free_func(g_free);
	self->event_ids = g_ptr_array_new_with_free_func(g_free);
}

/* "string", "int", "timestamp", ...: the type's LQL spelling. */
static const gchar *
type_name(
	LqlValueType type
){
	switch (type)
	{
	case LQL_VALUE_TYPE_BOOLEAN:   return "boolean";
	case LQL_VALUE_TYPE_INT:       return "int";
	case LQL_VALUE_TYPE_DOUBLE:    return "double";
	case LQL_VALUE_TYPE_STRING:    return "string";
	case LQL_VALUE_TYPE_TIMESTAMP: return "timestamp";
	case LQL_VALUE_TYPE_DURATION:  return "duration";
	case LQL_VALUE_TYPE_ARRAY:     return "array";
	case LQL_VALUE_TYPE_RECORD:    return "record";
	case LQL_VALUE_TYPE_NULL:      return "null";
	case LQL_VALUE_TYPE_ANY:
	default:                       return "any";
	}
}

/*
 * lattice_query_format_value_internal:
 *
 * One value as a cell shows it: timestamps in local time to the minute
 * (to the second when it has seconds), NULL as "", everything else as
 * LQL prints it.  Control characters (a message body's newlines) become
 * spaces, so a cell is always one line.
 */
gchar *
lattice_query_format_value_internal(
	const LqlValue *value
){
	gchar *text;
	gchar *p;

	if (value == NULL || lql_value_is_null(value))
		return g_strdup("");
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_TIMESTAMP)
	{
		g_autoptr(GDateTime) utc = NULL;
		g_autoptr(GDateTime) local = NULL;
		gint64 usec;

		usec = lql_value_get_timestamp(value);
		utc = g_date_time_new_from_unix_utc_usec(usec);
		local = utc != NULL ? g_date_time_to_local(utc) : NULL;
		if (local == NULL)
			return lql_value_to_string(value);
		return g_date_time_format(local, (usec / G_USEC_PER_SEC) % 60 != 0 ? "%Y-%m-%d %H:%M:%S" : "%Y-%m-%d %H:%M");
	}
	if (lql_value_get_value_type(value) == LQL_VALUE_TYPE_STRING)
		text = g_strdup(lql_value_get_string(value));
	else
		text = lql_value_to_string(value);
	if (text == NULL)
		return g_strdup("");
	for (p = text; *p != '\0'; p++)
		if ((guchar)*p < 0x20 || *p == 0x7f)
			*p = ' ';
	return text;
}

/* A value as a number, for charts: ints, doubles, durations, timestamps. */
static gdouble
value_number(
	const LqlValue *value
){
	if (value == NULL)
		return NAN;
	switch (lql_value_get_value_type(value))
	{
	case LQL_VALUE_TYPE_INT:
		return (gdouble)lql_value_get_int(value);
	case LQL_VALUE_TYPE_DOUBLE:
		return lql_value_get_double(value);
	case LQL_VALUE_TYPE_DURATION:
		return (gdouble)lql_value_get_duration(value) / G_USEC_PER_SEC;
	case LQL_VALUE_TYPE_TIMESTAMP:
		return (gdouble)lql_value_get_timestamp(value) / G_USEC_PER_SEC;
	case LQL_VALUE_TYPE_BOOLEAN:
		return lql_value_get_boolean(value) ? 1.0 : 0.0;
	default:
		return NAN;
	}
}

/* A string field of @row, or NULL. */
static gchar *
row_string(
	LqlRecord   *row,
	const gchar *name
){
	LqlValue *value;

	value = lql_record_get(row, name);
	if (value == NULL || lql_value_get_value_type(value) != LQL_VALUE_TYPE_STRING)
		return NULL;
	return g_strdup(lql_value_get_string(value));
}

/*
 * lattice_query_result_new_internal:
 * @table: an LQL result table
 * @warning: (nullable): shown above the rows (a search cut short)
 * @elapsed_ms: how long the query took
 *
 * Copies @table into display form.  A row is a message (it jumps) when it
 * has both a room_id and an event_id column, whatever else it shows.
 */
LatticeQueryResult *
lattice_query_result_new_internal(
	LqlTable    *table,
	const gchar *warning,
	gint64       elapsed_ms
){
	LatticeQueryResult *self;
	LqlChart *chart;
	guint n_columns;
	guint n_rows;
	guint r;
	guint c;

	self = g_object_new(LATTICE_TYPE_QUERY_RESULT, NULL);
	self->warning = g_strdup(warning);
	self->elapsed_ms = elapsed_ms;
	n_columns = lql_table_get_n_columns(table);
	n_rows = lql_table_get_n_rows(table);
	for (c = 0; c < n_columns; c++)
	{
		LqlColumn *column = lql_table_get_column(table, c);

		g_ptr_array_add(self->names, g_strdup(lql_column_get_name(column)));
		g_ptr_array_add(self->types, g_strdup(type_name(lql_column_get_column_type(column))));
	}
	for (r = 0; r < n_rows; r++)
	{
		LqlRecord *row = lql_table_get_row(table, r);

		for (c = 0; c < n_columns; c++)
		{
			LqlValue *value = lql_record_get(row, g_ptr_array_index(self->names, c));
			gdouble number = value_number(value);
			gboolean is_null = value == NULL || lql_value_is_null(value);

			g_ptr_array_add(self->cells, lattice_query_format_value_internal(value));
			g_array_append_val(self->numbers, number);
			g_array_append_val(self->nulls, is_null);
		}
		g_ptr_array_add(self->room_ids, row_string(row, "room_id"));
		g_ptr_array_add(self->event_ids, row_string(row, "event_id"));
	}

	chart = lql_table_get_chart(table);
	if (chart != NULL)
	{
		const gchar * const *y = lql_chart_get_y(chart);

		self->chart_kind = g_strdup(lql_chart_kind_to_string(lql_chart_get_kind(chart)));
		self->chart_x = g_strdup(lql_chart_get_x(chart));
		self->chart_y = g_strdupv((gchar **)y);
	}
	return self;
}

/**
 * lattice_query_result_get_n_columns:
 * @self: a #LatticeQueryResult
 *
 * Returns: the number of columns
 */
guint
lattice_query_result_get_n_columns(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), 0);
	return self->names->len;
}

/**
 * lattice_query_result_get_column_name:
 * @self: a #LatticeQueryResult
 * @column: a column index
 *
 * Returns: (transfer none) (nullable): the column's name, or %NULL out of range
 */
const gchar *
lattice_query_result_get_column_name(
	LatticeQueryResult *self,
	guint               column
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return column < self->names->len ? g_ptr_array_index(self->names, column) : NULL;
}

/**
 * lattice_query_result_get_column_type:
 * @self: a #LatticeQueryResult
 * @column: a column index
 *
 * Returns: (transfer none) (nullable): the column's LQL type: "string",
 *   "int", "double", "boolean", "timestamp", "duration", "array",
 *   "record", "null" or "any"
 */
const gchar *
lattice_query_result_get_column_type(
	LatticeQueryResult *self,
	guint               column
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return column < self->types->len ? g_ptr_array_index(self->types, column) : NULL;
}

/**
 * lattice_query_result_find_column:
 * @self: a #LatticeQueryResult
 * @name: a column name
 *
 * Returns: the column's index, or -1
 */
gint
lattice_query_result_find_column(
	LatticeQueryResult *self,
	const gchar        *name
){
	guint i;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), -1);
	for (i = 0; i < self->names->len; i++)
		if (g_strcmp0(g_ptr_array_index(self->names, i), name) == 0)
			return (gint)i;
	return -1;
}

/**
 * lattice_query_result_get_n_rows:
 * @self: a #LatticeQueryResult
 *
 * Returns: the number of rows
 */
guint
lattice_query_result_get_n_rows(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), 0);
	return self->room_ids->len;
}

/**
 * lattice_query_result_get_cell:
 * @self: a #LatticeQueryResult
 * @row: a row index
 * @column: a column index
 *
 * Returns: (transfer none) (nullable): the cell as one line of display
 *   text ("" for NULL), or %NULL out of range
 */
const gchar *
lattice_query_result_get_cell(
	LatticeQueryResult *self,
	guint               row,
	guint               column
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	if (row >= self->room_ids->len || column >= self->names->len)
		return NULL;
	return g_ptr_array_index(self->cells, row * self->names->len + column);
}

/**
 * lattice_query_result_is_null:
 * @self: a #LatticeQueryResult
 * @row: a row index
 * @column: a column index
 *
 * Returns: whether the cell is NULL (shown as ""), as opposed to an
 *   empty string; %TRUE out of range
 */
gboolean
lattice_query_result_is_null(
	LatticeQueryResult *self,
	guint               row,
	guint               column
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), TRUE);
	if (row >= self->room_ids->len || column >= self->names->len)
		return TRUE;
	return g_array_index(self->nulls, gboolean, row * self->names->len + column);
}

/**
 * lattice_query_result_get_number:
 * @self: a #LatticeQueryResult
 * @row: a row index
 * @column: a column index
 * @value: (out): the cell as a number (timestamps in seconds since the
 *   epoch, durations in seconds)
 *
 * Returns: whether the cell is a number
 */
gboolean
lattice_query_result_get_number(
	LatticeQueryResult *self,
	guint               row,
	guint               column,
	gdouble            *value
){
	gdouble number;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), FALSE);
	if (row >= self->room_ids->len || column >= self->names->len)
		return FALSE;
	number = g_array_index(self->numbers, gdouble, row * self->names->len + column);
	if (isnan(number))
		return FALSE;
	if (value != NULL)
		*value = number;
	return TRUE;
}

/**
 * lattice_query_result_get_row_room_id:
 * @self: a #LatticeQueryResult
 * @row: a row index
 *
 * Returns: (transfer none) (nullable): the room of the message the row
 *   is, when the result kept a room_id column
 */
const gchar *
lattice_query_result_get_row_room_id(
	LatticeQueryResult *self,
	guint               row
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return row < self->room_ids->len ? g_ptr_array_index(self->room_ids, row) : NULL;
}

/**
 * lattice_query_result_get_row_event_id:
 * @self: a #LatticeQueryResult
 * @row: a row index
 *
 * Returns: (transfer none) (nullable): the message the row is, when the
 *   result kept an event_id column; with the room id, a jump target
 */
const gchar *
lattice_query_result_get_row_event_id(
	LatticeQueryResult *self,
	guint               row
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return row < self->event_ids->len ? g_ptr_array_index(self->event_ids, row) : NULL;
}

/**
 * lattice_query_result_get_warning:
 * @self: a #LatticeQueryResult
 *
 * Returns: (transfer none) (nullable): a note to show with the rows, e.g.
 *   that the search read only the newest search.max_rows messages
 */
const gchar *
lattice_query_result_get_warning(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return self->warning;
}

/**
 * lattice_query_result_get_elapsed_ms:
 * @self: a #LatticeQueryResult
 *
 * Returns: how long the query ran, in milliseconds
 */
gint64
lattice_query_result_get_elapsed_ms(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), 0);
	return self->elapsed_ms;
}

/**
 * lattice_query_result_get_chart_kind:
 * @self: a #LatticeQueryResult
 *
 * Returns: (transfer none) (nullable): the chart the query asked for
 *   ("bar", "line", "hbar", ...), or %NULL without a chart stage
 */
const gchar *
lattice_query_result_get_chart_kind(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return self->chart_kind;
}

/**
 * lattice_query_result_get_chart_x:
 * @self: a #LatticeQueryResult
 *
 * Returns: (transfer none) (nullable): the column on the chart's x axis
 */
const gchar *
lattice_query_result_get_chart_x(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return self->chart_x;
}

/**
 * lattice_query_result_get_chart_y:
 * @self: a #LatticeQueryResult
 *
 * Returns: (transfer none) (nullable) (array zero-terminated=1): the
 *   columns the chart plots
 */
const gchar * const *
lattice_query_result_get_chart_y(
	LatticeQueryResult *self
){
	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	return (const gchar * const *)self->chart_y;
}

/* ── Output ──────────────────────────────────────────────────────────── */

/* Display width of a cell, in characters (good enough for a terminal). */
static glong
cell_width(
	const gchar *text
){
	return g_utf8_strlen(text, -1);
}

/* Appends @text padded to @width characters. */
static void
append_padded(
	GString     *out,
	const gchar *text,
	glong        width
){
	glong n;

	g_string_append(out, text);
	for (n = cell_width(text); n < width; n++)
		g_string_append_c(out, ' ');
}

/**
 * lattice_query_result_to_text:
 * @self: a #LatticeQueryResult
 *
 * The result as an aligned plain-text table: a header, a rule, then one
 * line per row; the warning, if any, comes last.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_query_result_to_text(
	LatticeQueryResult *self
){
	g_autofree glong *widths = NULL;
	GString *out;
	guint n_rows;
	guint n_cols;
	guint r;
	guint c;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	n_rows = lattice_query_result_get_n_rows(self);
	n_cols = self->names->len;
	widths = g_new0(glong, MAX(n_cols, 1));
	for (c = 0; c < n_cols; c++)
	{
		widths[c] = cell_width(g_ptr_array_index(self->names, c));
		for (r = 0; r < n_rows; r++)
			widths[c] = MAX(widths[c], cell_width(lattice_query_result_get_cell(self, r, c)));
	}
	out = g_string_new(NULL);
	for (c = 0; c < n_cols; c++)
	{
		if (c > 0)
			g_string_append(out, "  ");
		append_padded(out, g_ptr_array_index(self->names, c), c + 1 < n_cols ? widths[c] : 0);
	}
	g_string_append_c(out, '\n');
	for (c = 0; c < n_cols; c++)
	{
		glong i;

		if (c > 0)
			g_string_append(out, "  ");
		for (i = 0; i < widths[c]; i++)
			g_string_append_c(out, '-');
	}
	g_string_append_c(out, '\n');
	for (r = 0; r < n_rows; r++)
	{
		for (c = 0; c < n_cols; c++)
		{
			if (c > 0)
				g_string_append(out, "  ");
			append_padded(out, lattice_query_result_get_cell(self, r, c), c + 1 < n_cols ? widths[c] : 0);
		}
		g_string_append_c(out, '\n');
	}
	if (self->warning != NULL)
		g_string_append_printf(out, "(%s)\n", self->warning);
	return g_string_free(out, FALSE);
}

/* One CSV field: quoted when it holds a separator, a quote or a newline. */
static void
append_csv_field(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	if (strpbrk(text, ",\"\r\n") == NULL)
	{
		g_string_append(out, text);
		return;
	}
	g_string_append_c(out, '"');
	for (p = text; *p != '\0'; p++)
	{
		if (*p == '"')
			g_string_append_c(out, '"');
		g_string_append_c(out, *p);
	}
	g_string_append_c(out, '"');
}

/**
 * lattice_query_result_to_csv:
 * @self: a #LatticeQueryResult
 *
 * The result as CSV (RFC 4180, comma-separated, a header line).
 *
 * Returns: (transfer full): the CSV text
 */
gchar *
lattice_query_result_to_csv(
	LatticeQueryResult *self
){
	GString *out;
	guint r;
	guint c;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	out = g_string_new(NULL);
	for (c = 0; c < self->names->len; c++)
	{
		if (c > 0)
			g_string_append_c(out, ',');
		append_csv_field(out, g_ptr_array_index(self->names, c));
	}
	g_string_append_c(out, '\n');
	for (r = 0; r < lattice_query_result_get_n_rows(self); r++)
	{
		for (c = 0; c < self->names->len; c++)
		{
			if (c > 0)
				g_string_append_c(out, ',');
			append_csv_field(out, lattice_query_result_get_cell(self, r, c));
		}
		g_string_append_c(out, '\n');
	}
	return g_string_free(out, FALSE);
}

/**
 * lattice_query_result_to_json:
 * @self: a #LatticeQueryResult
 *
 * The result as a JSON array of objects, one per row; numbers stay
 * numbers, everything else is the cell's display text, NULL is null.
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
lattice_query_result_to_json(
	LatticeQueryResult *self
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonGenerator) generator = NULL;
	g_autoptr(JsonNode) root = NULL;
	guint r;
	guint c;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	builder = json_builder_new();
	json_builder_begin_array(builder);
	for (r = 0; r < lattice_query_result_get_n_rows(self); r++)
	{
		json_builder_begin_object(builder);
		for (c = 0; c < self->names->len; c++)
		{
			const gchar *type = g_ptr_array_index(self->types, c);
			const gchar *cell = lattice_query_result_get_cell(self, r, c);
			gdouble number;

			json_builder_set_member_name(builder, g_ptr_array_index(self->names, c));
			if (lattice_query_result_is_null(self, r, c))
				json_builder_add_null_value(builder);
			else if ((strcmp(type, "int") == 0 || strcmp(type, "double") == 0) &&
			         lattice_query_result_get_number(self, r, c, &number))
			{
				if (strcmp(type, "int") == 0)
					json_builder_add_int_value(builder, (gint64)number);
				else
					json_builder_add_double_value(builder, number);
			}
			else if (strcmp(type, "boolean") == 0)
				json_builder_add_boolean_value(builder, g_ascii_strcasecmp(cell, "true") == 0);
			else
				json_builder_add_string_value(builder, cell);
		}
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	root = json_builder_get_root(builder);
	generator = json_generator_new();
	json_generator_set_pretty(generator, TRUE);
	json_generator_set_root(generator, root);
	return json_generator_to_data(generator, NULL);
}

/**
 * lattice_query_result_render_chart_text:
 * @self: a #LatticeQueryResult
 * @width: the columns available for one line (at least 20)
 * @max_bars: the most rows to draw (0: all)
 *
 * Draws the chart the query asked for as horizontal text bars, one line
 * per row: the x value, a bar scaled to the largest first y value, and
 * the value.  Any chart kind draws this way in text; GTK draws the real
 * thing from the same columns.  Without a chart (or numbers to draw),
 * returns %NULL.
 *
 * Returns: (transfer full) (nullable): the chart text
 */
gchar *
lattice_query_result_render_chart_text(
	LatticeQueryResult *self,
	guint               width,
	guint               max_bars
){
	GString *out;
	gint x;
	gint y;
	guint n;
	guint r;
	gdouble max;
	glong label_width;
	glong bar_space;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(self), NULL);
	if (self->chart_kind == NULL || self->chart_y == NULL || self->chart_y[0] == NULL)
		return NULL;
	x = self->chart_x != NULL ? lattice_query_result_find_column(self, self->chart_x) : -1;
	y = lattice_query_result_find_column(self, self->chart_y[0]);
	if (y < 0)
		return NULL;
	n = lattice_query_result_get_n_rows(self);
	if (max_bars > 0)
		n = MIN(n, max_bars);
	max = 0;
	label_width = 1;
	for (r = 0; r < n; r++)
	{
		gdouble value;

		if (lattice_query_result_get_number(self, r, (guint)y, &value))
			max = MAX(max, value);
		if (x >= 0)
			label_width = MAX(label_width, cell_width(lattice_query_result_get_cell(self, r, (guint)x)));
	}
	if (max <= 0)
		return NULL;
	width = MAX(width, 20);
	label_width = MIN(label_width, (glong)width / 3);
	bar_space = (glong)width - label_width - 12;
	if (bar_space < 4)
		bar_space = 4;

	out = g_string_new(NULL);
	for (r = 0; r < n; r++)
	{
		g_autofree gchar *label = NULL;
		gdouble value = 0;
		glong len;
		glong i;

		label = x >= 0 ? g_strdup(lattice_query_result_get_cell(self, r, (guint)x)) : g_strdup_printf("%u", r + 1);
		if (cell_width(label) > label_width)
		{
			gchar *cut = g_utf8_substring(label, 0, label_width);

			g_free(label);
			label = cut;
		}
		append_padded(out, label, label_width);
		g_string_append(out, " \xe2\x94\x82");  /* │ */
		lattice_query_result_get_number(self, r, (guint)y, &value);
		len = (glong)((value / max) * (gdouble)bar_space + 0.5);
		for (i = 0; i < len; i++)
			g_string_append(out, "\xe2\x96\x88");  /* █ */
		g_string_append_printf(out, " %s\n", lattice_query_result_get_cell(self, r, (guint)y));
	}
	return g_string_free(out, FALSE);
}

/* ── a result from the daemon (src/ipc/) ─────────────────────────────── */

static const gchar *
string_at(
	GPtrArray *array,
	guint      index
){
	return index < array->len ? array->pdata[index] : NULL;
}

/*
 * lattice_query_result_to_ipc_internal:
 *
 * The whole result, for a client: unlike lattice_query_result_to_json(),
 * which is for people and programs, this keeps the display text, the
 * numbers and where each row leads.
 */
JsonObject *
lattice_query_result_to_ipc_internal(
	LatticeQueryResult *self
){
	JsonObject *object = json_object_new();
	JsonArray *columns = json_array_new();
	JsonArray *rows = json_array_new();
	guint n = self->names->len;
	guint n_rows = lattice_query_result_get_n_rows(self);
	guint r;
	guint c;

	for (c = 0; c < n; c++)
	{
		JsonObject *column = json_object_new();

		lattice_ipc_set_string(column, "name", self->names->pdata[c]);
		lattice_ipc_set_string(column, "type", self->types->pdata[c]);
		json_array_add_object_element(columns, column);
	}
	for (r = 0; r < n_rows; r++)
	{
		JsonObject *row = json_object_new();
		JsonArray *cells = json_array_new();
		JsonArray *numbers = json_array_new();

		for (c = 0; c < n; c++)
		{
			guint at = r * n + c;
			const gchar *text = string_at(self->cells, at);
			gdouble number = g_array_index(self->numbers, gdouble, at);

			/* null: the value was NULL, not an empty text */
			if (g_array_index(self->nulls, gboolean, at) || text == NULL || !g_utf8_validate(text, -1, NULL))
				json_array_add_null_element(cells);
			else
				json_array_add_string_element(cells, text);
			if (isfinite(number))
				json_array_add_double_element(numbers, number);
			else
				json_array_add_null_element(numbers);
		}
		json_object_set_array_member(row, "cells", cells);
		json_object_set_array_member(row, "numbers", numbers);
		lattice_ipc_set_string(row, "room", string_at(self->room_ids, r));
		lattice_ipc_set_string(row, "event_id", string_at(self->event_ids, r));
		json_array_add_object_element(rows, row);
	}
	json_object_set_array_member(object, "columns", columns);
	json_object_set_array_member(object, "rows", rows);
	lattice_ipc_set_string(object, "warning", self->warning);
	json_object_set_int_member(object, "elapsed_ms", self->elapsed_ms);
	lattice_ipc_set_string(object, "chart_kind", self->chart_kind);
	lattice_ipc_set_string(object, "chart_x", self->chart_x);
	lattice_ipc_set_strv(object, "chart_y", (const gchar * const *)self->chart_y);
	return object;
}

LatticeQueryResult *
lattice_query_result_new_from_ipc_internal(
	JsonObject *object
){
	LatticeQueryResult *self = g_object_new(LATTICE_TYPE_QUERY_RESULT, NULL);
	JsonArray *columns = lattice_ipc_get_array(object, "columns");
	JsonArray *rows = lattice_ipc_get_array(object, "rows");
	guint n = columns != NULL ? json_array_get_length(columns) : 0;
	guint r;
	guint c;

	for (c = 0; c < n; c++)
	{
		JsonNode *node = json_array_get_element(columns, c);
		JsonObject *column = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *name = lattice_ipc_get_string(column, "name");
		const gchar *type = lattice_ipc_get_string(column, "type");

		g_ptr_array_add(self->names, g_strdup(name != NULL ? name : ""));
		g_ptr_array_add(self->types, g_strdup(type != NULL ? type : "string"));
	}
	for (r = 0; rows != NULL && r < json_array_get_length(rows); r++)
	{
		JsonNode *node = json_array_get_element(rows, r);
		JsonObject *row = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		JsonArray *cells = lattice_ipc_get_array(row, "cells");
		JsonArray *numbers = lattice_ipc_get_array(row, "numbers");

		/* every row has every column, whatever came */
		for (c = 0; c < n; c++)
		{
			JsonNode *cell = cells != NULL && c < json_array_get_length(cells) ? json_array_get_element(cells, c)
			                                                                   : NULL;
			JsonNode *value = numbers != NULL && c < json_array_get_length(numbers)
				? json_array_get_element(numbers, c) : NULL;
			gboolean text = cell != NULL && JSON_NODE_HOLDS_VALUE(cell) &&
			                json_node_get_value_type(cell) == G_TYPE_STRING;
			gboolean null = !text;
			gdouble number = value != NULL && JSON_NODE_HOLDS_VALUE(value) ? json_node_get_double(value) : NAN;

			g_ptr_array_add(self->cells, g_strdup(text ? json_node_get_string(cell) : ""));
			g_array_append_val(self->numbers, number);
			g_array_append_val(self->nulls, null);
		}
		g_ptr_array_add(self->room_ids, g_strdup(lattice_ipc_get_string(row, "room")));
		g_ptr_array_add(self->event_ids, g_strdup(lattice_ipc_get_string(row, "event_id")));
	}
	self->warning = g_strdup(lattice_ipc_get_string(object, "warning"));
	self->elapsed_ms = lattice_ipc_get_int(object, "elapsed_ms", 0);
	self->chart_kind = g_strdup(lattice_ipc_get_string(object, "chart_kind"));
	self->chart_x = g_strdup(lattice_ipc_get_string(object, "chart_x"));
	self->chart_y = lattice_ipc_get_strv(object, "chart_y");
	return self;
}
