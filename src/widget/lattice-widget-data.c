/* lattice-widget-data.c - what a widget shows, as typed data
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A widget never draws itself.  Its provider (LQL, a Matrix model, a
 * plugin) produces a LatticeWidgetData: one of a few shapes (text, a big
 * number, a list, a table, a chart, a progress bar, key/value rows, links,
 * empty, error), and each frontend draws the shape its own way.  GTK uses
 * cards, cairo charts and list rows; the terminal uses
 * lattice_widget_data_render_text().
 *
 * Data from a plugin is untrusted.  lattice_widget_data_new_from_json()
 * reads it strictly:
 *
 *   - the text is at most LATTICE_WIDGET_DATA_JSON_MAX bytes, valid
 *     UTF-8, nested at most LATTICE_WIDGET_DATA_MAX_DEPTH deep (checked
 *     with a scan before json-glib sees it, so a hostile nesting cannot
 *     exhaust the parser's stack);
 *   - every string is plain text of at most LATTICE_WIDGET_DATA_STRING_MAX
 *     bytes; titles and cells are cleaned to one line, a text body keeps
 *     newlines and tabs only;
 *   - at most LATTICE_WIDGET_DATA_MAX_ITEMS rows, ..._MAX_COLUMNS columns,
 *     ..._MAX_SERIES series; numbers are finite;
 *   - icons are symbolic icon names ([a-z0-9-], at most 64), never paths;
 *   - actions are open_room, open_event, open_uri or plugin; a command
 *     action is refused (only built-in widgets may run commands).
 *
 * Anything else is LATTICE_ERROR_INVALID with a message that names the
 * problem, and the widget shows that error instead of the data.
 */

#include "lattice.h"

#include <json-glib/json-glib.h>
#include <math.h>
#include <string.h>

/* ── LatticeWidgetItem ───────────────────────────────────────────────── */

struct _LatticeWidgetItem
{
	gint                 ref_count;
	gchar               *title;
	gchar               *subtitle;
	gchar               *icon;
	gchar               *badge;
	gchar               *value;
	gint64               time;
	LatticeWidgetAction *action;
};

G_DEFINE_BOXED_TYPE(LatticeWidgetItem, lattice_widget_item, lattice_widget_item_ref, lattice_widget_item_unref)

/*
 * clean_line:
 *
 * @text as one line: control characters (newlines included) become
 * spaces, runs of space are kept, and the result is cut to
 * LATTICE_WIDGET_DATA_STRING_MAX bytes on a character boundary.  Invalid
 * UTF-8 is made valid.  NULL stays NULL.
 */
static gchar *
clean_line(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	out = g_string_new(NULL);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (out->len + 6 > LATTICE_WIDGET_DATA_STRING_MAX)
			break;
		if (g_unichar_iscntrl(c))
			g_string_append_c(out, ' ');
		else
			g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

/* @text as a body: like clean_line(), but newlines and tabs survive */
static gchar *
clean_body(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	out = g_string_new(NULL);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (out->len + 6 > LATTICE_WIDGET_DATA_STRING_MAX)
			break;
		if (c == '\n' || c == '\t')
			g_string_append_unichar(out, c);
		else if (g_unichar_iscntrl(c))
			g_string_append_c(out, ' ');
		else
			g_string_append_unichar(out, c);
	}
	return g_string_free(out, FALSE);
}

/* a symbolic icon name: [a-z0-9-], 1..64 bytes; anything else is NULL */
static gboolean
valid_icon(
	const gchar *icon
){
	const gchar *p;
	gsize len;

	if (icon == NULL)
		return FALSE;
	len = strlen(icon);
	if (len == 0 || len > 64)
		return FALSE;
	for (p = icon; *p != '\0'; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-')
			return FALSE;
	}
	return TRUE;
}

/**
 * lattice_widget_item_new:
 * @title: the row's title (cleaned to one line)
 *
 * A row of a list, key/value or links widget.
 *
 * Returns: (transfer full): the item
 */
LatticeWidgetItem *
lattice_widget_item_new(
	const gchar *title
){
	LatticeWidgetItem *self = g_new0(LatticeWidgetItem, 1);

	self->ref_count = 1;
	self->title = clean_line(title != NULL ? title : "");
	return self;
}

/**
 * lattice_widget_item_ref:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (transfer full): @self
 */
LatticeWidgetItem *
lattice_widget_item_ref(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lattice_widget_item_unref:
 * @self: (transfer full): a #LatticeWidgetItem
 *
 * Drops a reference; the last one frees the item.
 */
void
lattice_widget_item_unref(
	LatticeWidgetItem *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->title);
	g_free(self->subtitle);
	g_free(self->icon);
	g_free(self->badge);
	g_free(self->value);
	if (self->action != NULL)
		lattice_widget_action_unref(self->action);
	g_free(self);
}

/**
 * lattice_widget_item_set_subtitle:
 * @self: a #LatticeWidgetItem
 * @subtitle: (nullable): a second line (cleaned to one line)
 *
 * Sets the row's second line.
 */
void
lattice_widget_item_set_subtitle(
	LatticeWidgetItem *self,
	const gchar       *subtitle
){
	g_return_if_fail(self != NULL);
	g_free(self->subtitle);
	self->subtitle = clean_line(subtitle);
}

/**
 * lattice_widget_item_set_icon:
 * @self: a #LatticeWidgetItem
 * @icon: (nullable): a symbolic icon name (`[a-z0-9-]`, at most 64
 *   bytes); anything else is dropped
 *
 * Sets the row's icon.  Never a path: frontends look the name up in their
 * icon theme (GTK) or ignore it (the terminal).
 */
void
lattice_widget_item_set_icon(
	LatticeWidgetItem *self,
	const gchar       *icon
){
	g_return_if_fail(self != NULL);
	g_free(self->icon);
	self->icon = valid_icon(icon) ? g_strdup(icon) : NULL;
}

/**
 * lattice_widget_item_set_badge:
 * @self: a #LatticeWidgetItem
 * @badge: (nullable): a short tag drawn at the row's end ("3", "open")
 *
 * Sets the row's badge.
 */
void
lattice_widget_item_set_badge(
	LatticeWidgetItem *self,
	const gchar       *badge
){
	g_return_if_fail(self != NULL);
	g_free(self->badge);
	self->badge = clean_line(badge);
}

/**
 * lattice_widget_item_set_value:
 * @self: a #LatticeWidgetItem
 * @value: (nullable): the row's value (the "value" of a key/value row)
 *
 * Sets the row's value.
 */
void
lattice_widget_item_set_value(
	LatticeWidgetItem *self,
	const gchar       *value
){
	g_return_if_fail(self != NULL);
	g_free(self->value);
	self->value = clean_line(value);
}

/**
 * lattice_widget_item_set_time:
 * @self: a #LatticeWidgetItem
 * @unix_seconds: when the row happened, in seconds since 1970 (0: none)
 *
 * Sets the row's time; frontends show it as a relative label.
 */
void
lattice_widget_item_set_time(
	LatticeWidgetItem *self,
	gint64             unix_seconds
){
	g_return_if_fail(self != NULL);
	self->time = unix_seconds > 0 ? unix_seconds : 0;
}

/**
 * lattice_widget_item_set_action:
 * @self: a #LatticeWidgetItem
 * @action: (nullable): what activating the row does
 *
 * Sets the row's action.
 */
void
lattice_widget_item_set_action(
	LatticeWidgetItem   *self,
	LatticeWidgetAction *action
){
	g_return_if_fail(self != NULL);
	if (action != NULL)
		lattice_widget_action_ref(action);
	if (self->action != NULL)
		lattice_widget_action_unref(self->action);
	self->action = action;
}

/**
 * lattice_widget_item_get_title:
 * @self: a #LatticeWidgetItem
 *
 * Returns: the title
 */
const gchar *
lattice_widget_item_get_title(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->title;
}

/**
 * lattice_widget_item_get_subtitle:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (nullable): the second line
 */
const gchar *
lattice_widget_item_get_subtitle(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->subtitle;
}

/**
 * lattice_widget_item_get_icon:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (nullable): the symbolic icon name
 */
const gchar *
lattice_widget_item_get_icon(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->icon;
}

/**
 * lattice_widget_item_get_badge:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (nullable): the badge
 */
const gchar *
lattice_widget_item_get_badge(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->badge;
}

/**
 * lattice_widget_item_get_value:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (nullable): the value
 */
const gchar *
lattice_widget_item_get_value(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->value;
}

/**
 * lattice_widget_item_get_time:
 * @self: a #LatticeWidgetItem
 *
 * Returns: seconds since 1970, or 0 for none
 */
gint64
lattice_widget_item_get_time(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, 0);
	return self->time;
}

/**
 * lattice_widget_item_get_action:
 * @self: a #LatticeWidgetItem
 *
 * Returns: (transfer none) (nullable): what activating the row does
 */
LatticeWidgetAction *
lattice_widget_item_get_action(
	LatticeWidgetItem *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->action;
}

/* ── LatticeWidgetData ───────────────────────────────────────────────── */

typedef struct
{
	gchar  *name;
	GArray *values;  /* gdouble, one per label */
} Series;

struct _LatticeWidgetData
{
	GObject                parent_instance;
	LatticeWidgetDataKind  kind;
	gchar                 *text;        /* text, empty, error; stat's value */
	gchar                 *footer;
	gchar                 *stat_label;
	gchar                 *stat_delta;
	gint                   stat_trend;  /* -1, 0, 1 */
	GPtrArray             *items;       /* LatticeWidgetItem */
	GPtrArray             *columns;     /* gchar* */
	GPtrArray             *rows;        /* GPtrArray of gchar*, one per row */
	GPtrArray             *row_actions; /* LatticeWidgetAction* or NULL, one per row */
	gchar                 *chart_kind;
	GPtrArray             *labels;      /* gchar* */
	GPtrArray             *series;      /* Series* */
	gdouble                fraction;
};

G_DEFINE_FINAL_TYPE(LatticeWidgetData, lattice_widget_data, G_TYPE_OBJECT)

static const GEnumValue data_kind_values[] = {
	{ LATTICE_WIDGET_DATA_TEXT, "LATTICE_WIDGET_DATA_TEXT", "text" },
	{ LATTICE_WIDGET_DATA_STAT, "LATTICE_WIDGET_DATA_STAT", "stat" },
	{ LATTICE_WIDGET_DATA_LIST, "LATTICE_WIDGET_DATA_LIST", "list" },
	{ LATTICE_WIDGET_DATA_TABLE, "LATTICE_WIDGET_DATA_TABLE", "table" },
	{ LATTICE_WIDGET_DATA_CHART, "LATTICE_WIDGET_DATA_CHART", "chart" },
	{ LATTICE_WIDGET_DATA_PROGRESS, "LATTICE_WIDGET_DATA_PROGRESS", "progress" },
	{ LATTICE_WIDGET_DATA_KEY_VALUE, "LATTICE_WIDGET_DATA_KEY_VALUE", "key-value" },
	{ LATTICE_WIDGET_DATA_LINKS, "LATTICE_WIDGET_DATA_LINKS", "links" },
	{ LATTICE_WIDGET_DATA_EMPTY, "LATTICE_WIDGET_DATA_EMPTY", "empty" },
	{ LATTICE_WIDGET_DATA_ERROR, "LATTICE_WIDGET_DATA_ERROR", "error" },
	{ 0, NULL, NULL }
};

/* JSON spellings of the kinds, in enum order */
static const gchar * const kind_names[] = {
	"text", "stat", "list", "table", "chart", "progress", "key_value", "links", "empty", "error", NULL
};

/**
 * lattice_widget_data_kind_get_type:
 *
 * Returns: the #GType of #LatticeWidgetDataKind
 */
GType
lattice_widget_data_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeWidgetDataKind"),
		                                              data_kind_values));
	return (GType)id;
}

/**
 * lattice_widget_data_kind_to_string:
 * @kind: a #LatticeWidgetDataKind
 *
 * Returns: the kind as the JSON data spells it ("list", "key_value", …)
 */
const gchar *
lattice_widget_data_kind_to_string(
	LatticeWidgetDataKind kind
){
	if ((guint)kind >= G_N_ELEMENTS(kind_names) - 1)
		return "error";
	return kind_names[kind];
}

static void
series_free(
	gpointer data
){
	Series *s = data;

	g_free(s->name);
	g_array_unref(s->values);
	g_free(s);
}

static void
row_action_free(
	gpointer data
){
	if (data != NULL)
		lattice_widget_action_unref(data);
}

static void
lattice_widget_data_finalize(
	GObject *object
){
	LatticeWidgetData *self = LATTICE_WIDGET_DATA(object);

	g_free(self->text);
	g_free(self->footer);
	g_free(self->stat_label);
	g_free(self->stat_delta);
	g_free(self->chart_kind);
	g_ptr_array_unref(self->items);
	g_ptr_array_unref(self->columns);
	g_ptr_array_unref(self->rows);
	g_ptr_array_unref(self->row_actions);
	g_ptr_array_unref(self->labels);
	g_ptr_array_unref(self->series);
	G_OBJECT_CLASS(lattice_widget_data_parent_class)->finalize(object);
}

static void
lattice_widget_data_class_init(
	LatticeWidgetDataClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_widget_data_finalize;
}

static void
lattice_widget_data_init(
	LatticeWidgetData *self
){
	self->items = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_widget_item_unref);
	self->columns = g_ptr_array_new_with_free_func(g_free);
	self->rows = g_ptr_array_new_with_free_func((GDestroyNotify)g_ptr_array_unref);
	self->row_actions = g_ptr_array_new_with_free_func(row_action_free);
	self->labels = g_ptr_array_new_with_free_func(g_free);
	self->series = g_ptr_array_new_with_free_func(series_free);
}

static LatticeWidgetData *
data_new(
	LatticeWidgetDataKind kind
){
	LatticeWidgetData *self = g_object_new(LATTICE_TYPE_WIDGET_DATA, NULL);

	self->kind = kind;
	return self;
}

/**
 * lattice_widget_data_new_text:
 * @text: plain text (newlines and tabs kept, other control characters
 *   dropped, cut at %LATTICE_WIDGET_DATA_STRING_MAX bytes)
 *
 * Returns: (transfer full): a text widget's data
 */
LatticeWidgetData *
lattice_widget_data_new_text(
	const gchar *text
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_TEXT);

	self->text = clean_body(text != NULL ? text : "");
	return self;
}

/**
 * lattice_widget_data_new_empty:
 * @message: (nullable): what to say ("No unread rooms")
 *
 * Returns: (transfer full): data that says there is nothing to show
 */
LatticeWidgetData *
lattice_widget_data_new_empty(
	const gchar *message
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_EMPTY);

	self->text = clean_line(message != NULL ? message : "Nothing to show");
	return self;
}

/**
 * lattice_widget_data_new_error:
 * @message: (nullable): what went wrong
 *
 * Returns: (transfer full): data that says the widget failed
 */
LatticeWidgetData *
lattice_widget_data_new_error(
	const gchar *message
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_ERROR);

	self->text = clean_body(message != NULL ? message : "The widget failed");
	return self;
}

/**
 * lattice_widget_data_new_stat:
 * @value: the big value ("42", "3.2 s")
 * @label: (nullable): what it counts ("open issues")
 * @delta: (nullable): a change to show beside it ("+3")
 * @trend: -1 down, 0 flat, 1 up (clamped)
 *
 * Returns: (transfer full): a one-number widget's data
 */
LatticeWidgetData *
lattice_widget_data_new_stat(
	const gchar *value,
	const gchar *label,
	const gchar *delta,
	gint         trend
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_STAT);

	self->text = clean_line(value != NULL ? value : "");
	self->stat_label = clean_line(label);
	self->stat_delta = clean_line(delta);
	self->stat_trend = CLAMP(trend, -1, 1);
	return self;
}

/**
 * lattice_widget_data_new_list:
 * @kind: %LATTICE_WIDGET_DATA_LIST, %LATTICE_WIDGET_DATA_KEY_VALUE or
 *   %LATTICE_WIDGET_DATA_LINKS
 *
 * Data made of rows; add them with lattice_widget_data_add_item().
 *
 * Returns: (transfer full): the data
 */
LatticeWidgetData *
lattice_widget_data_new_list(
	LatticeWidgetDataKind kind
){
	g_return_val_if_fail(kind == LATTICE_WIDGET_DATA_LIST || kind == LATTICE_WIDGET_DATA_KEY_VALUE ||
	                     kind == LATTICE_WIDGET_DATA_LINKS, NULL);
	return data_new(kind);
}

/**
 * lattice_widget_data_new_table:
 * @columns: (array zero-terminated=1): the column names (at most
 *   %LATTICE_WIDGET_DATA_MAX_COLUMNS; more are dropped)
 *
 * A table; add rows with lattice_widget_data_add_row().
 *
 * Returns: (transfer full): the data
 */
LatticeWidgetData *
lattice_widget_data_new_table(
	const gchar * const *columns
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_TABLE);
	guint i;

	for (i = 0; columns != NULL && columns[i] != NULL && i < LATTICE_WIDGET_DATA_MAX_COLUMNS; i++)
		g_ptr_array_add(self->columns, clean_line(columns[i]));
	return self;
}

/**
 * lattice_widget_data_new_chart:
 * @chart_kind: "bar", "hbar" or "line" (anything else is "bar")
 * @labels: (array zero-terminated=1): one label per point (at most
 *   %LATTICE_WIDGET_DATA_MAX_ITEMS)
 *
 * A chart; add series with lattice_widget_data_add_series().
 *
 * Returns: (transfer full): the data
 */
LatticeWidgetData *
lattice_widget_data_new_chart(
	const gchar         *chart_kind,
	const gchar * const *labels
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_CHART);
	guint i;

	self->chart_kind = g_strdup(g_strcmp0(chart_kind, "hbar") == 0 || g_strcmp0(chart_kind, "line") == 0 ? chart_kind
	                                                                                                       : "bar");
	for (i = 0; labels != NULL && labels[i] != NULL && i < LATTICE_WIDGET_DATA_MAX_ITEMS; i++)
		g_ptr_array_add(self->labels, clean_line(labels[i]));
	return self;
}

/**
 * lattice_widget_data_new_progress:
 * @fraction: how far along, from 0 to 1 (clamped; NaN is 0)
 * @label: (nullable): what is progressing
 *
 * Returns: (transfer full): a progress widget's data
 */
LatticeWidgetData *
lattice_widget_data_new_progress(
	gdouble      fraction,
	const gchar *label
){
	LatticeWidgetData *self = data_new(LATTICE_WIDGET_DATA_PROGRESS);

	self->fraction = isfinite(fraction) ? CLAMP(fraction, 0.0, 1.0) : 0.0;
	self->text = clean_line(label != NULL ? label : "");
	return self;
}

/**
 * lattice_widget_data_add_item:
 * @self: list, key/value or links data
 * @item: the row
 *
 * Appends a row.  Past %LATTICE_WIDGET_DATA_MAX_ITEMS rows it is dropped.
 *
 * Returns: %TRUE if it was added
 */
gboolean
lattice_widget_data_add_item(
	LatticeWidgetData *self,
	LatticeWidgetItem *item
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), FALSE);
	g_return_val_if_fail(item != NULL, FALSE);
	if (self->items->len >= LATTICE_WIDGET_DATA_MAX_ITEMS)
		return FALSE;
	g_ptr_array_add(self->items, lattice_widget_item_ref(item));
	return TRUE;
}

/**
 * lattice_widget_data_add_row:
 * @self: table data
 * @cells: (array zero-terminated=1): the row's cells (missing ones are
 *   empty, extra ones dropped)
 * @action: (nullable): what activating the row does
 *
 * Appends a table row.  Past %LATTICE_WIDGET_DATA_MAX_ITEMS rows it is
 * dropped.
 *
 * Returns: %TRUE if it was added
 */
gboolean
lattice_widget_data_add_row(
	LatticeWidgetData   *self,
	const gchar * const *cells,
	LatticeWidgetAction *action
){
	GPtrArray *row;
	gboolean ended = FALSE;
	guint i;

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), FALSE);
	if (self->rows->len >= LATTICE_WIDGET_DATA_MAX_ITEMS)
		return FALSE;
	row = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < self->columns->len; i++)
	{
		const gchar *cell = NULL;

		if (!ended && cells != NULL && cells[i] != NULL)
			cell = cells[i];
		else
			ended = TRUE;
		g_ptr_array_add(row, clean_line(cell != NULL ? cell : ""));
	}
	g_ptr_array_add(self->rows, row);
	g_ptr_array_add(self->row_actions, action != NULL ? lattice_widget_action_ref(action) : NULL);
	return TRUE;
}

/**
 * lattice_widget_data_add_series:
 * @self: chart data
 * @name: (nullable): the series name
 * @values: (array length=n_values): one value per label
 * @n_values: how many values (cut or padded with 0 to the labels)
 *
 * Appends a series.  Past %LATTICE_WIDGET_DATA_MAX_SERIES it is dropped;
 * a value that is not finite is 0.
 *
 * Returns: %TRUE if it was added
 */
gboolean
lattice_widget_data_add_series(
	LatticeWidgetData *self,
	const gchar       *name,
	const gdouble     *values,
	guint              n_values
){
	Series *s;
	guint i;

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), FALSE);
	if (self->series->len >= LATTICE_WIDGET_DATA_MAX_SERIES)
		return FALSE;
	s = g_new0(Series, 1);
	s->name = clean_line(name != NULL ? name : "");
	s->values = g_array_sized_new(FALSE, TRUE, sizeof(gdouble), self->labels->len);
	for (i = 0; i < self->labels->len; i++)
	{
		gdouble v = i < n_values && values != NULL && isfinite(values[i]) ? values[i] : 0.0;

		g_array_append_val(s->values, v);
	}
	g_ptr_array_add(self->series, s);
	return TRUE;
}

/**
 * lattice_widget_data_set_footer:
 * @self: a #LatticeWidgetData
 * @footer: (nullable): a small caption under the content ("12 more")
 *
 * Sets the caption.
 */
void
lattice_widget_data_set_footer(
	LatticeWidgetData *self,
	const gchar       *footer
){
	g_return_if_fail(LATTICE_IS_WIDGET_DATA(self));
	g_free(self->footer);
	self->footer = clean_line(footer);
}

/* ── reading untrusted JSON ──────────────────────────────────────────── */

/*
 * nesting_ok:
 *
 * Whether @json nests arrays and objects at most @max deep, counted
 * outside strings.  Runs before json-glib so the parser never recurses
 * into a hostile depth.
 */
static gboolean
nesting_ok(
	const gchar *json,
	gsize        len,
	guint        max
){
	gboolean in_string = FALSE;
	gboolean escaped = FALSE;
	guint depth = 0;
	gsize i;

	for (i = 0; i < len; i++)
	{
		gchar c = json[i];

		if (in_string)
		{
			if (escaped)
				escaped = FALSE;
			else if (c == '\\')
				escaped = TRUE;
			else if (c == '"')
				in_string = FALSE;
			continue;
		}
		if (c == '"')
			in_string = TRUE;
		else if (c == '[' || c == '{')
		{
			if (++depth > max)
				return FALSE;
		}
		else if ((c == ']' || c == '}') && depth > 0)
			depth--;
	}
	return TRUE;
}

/* a string member of @object, or NULL when missing or not a string */
static const gchar *
member_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* a number member of @object (int or double), or FALSE */
static gboolean
member_number(
	JsonObject  *object,
	const gchar *name,
	gdouble     *value
){
	JsonNode *node = json_object_get_member(object, name);
	GType type;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node))
		return FALSE;
	type = json_node_get_value_type(node);
	if (type == G_TYPE_INT64)
		*value = (gdouble)json_node_get_int(node);
	else if (type == G_TYPE_DOUBLE)
		*value = json_node_get_double(node);
	else
		return FALSE;
	return isfinite(*value);
}

/* an array member of @object, or NULL */
static JsonArray *
member_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* a string that fits the per-string cap, or an error naming @what */
static gboolean
check_string(
	const gchar  *value,
	const gchar  *what,
	GError      **error
){
	if (value != NULL && strlen(value) > LATTICE_WIDGET_DATA_STRING_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: %s is longer than %u bytes", what,
		            LATTICE_WIDGET_DATA_STRING_MAX);
		return FALSE;
	}
	return TRUE;
}

/*
 * action_from_json:
 *
 * {"type": "room"|"event"|"uri"|"plugin", ...} as an action.  "command"
 * is refused: data from JSON comes from plugins.
 */
static LatticeWidgetAction *
action_from_json(
	JsonNode  *node,
	GError   **error
){
	JsonObject *object;
	const gchar *type;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: an action must be an object");
		return NULL;
	}
	object = json_node_get_object(node);
	type = member_string(object, "type");
	if (g_strcmp0(type, "room") == 0)
		return lattice_widget_action_new_open_room(member_string(object, "room_id"), error);
	if (g_strcmp0(type, "event") == 0)
		return lattice_widget_action_new_open_event(member_string(object, "room_id"),
		                                            member_string(object, "event_id"), error);
	if (g_strcmp0(type, "uri") == 0)
		return lattice_widget_action_new_open_uri(member_string(object, "uri"), error);
	if (g_strcmp0(type, "plugin") == 0)
		return lattice_widget_action_new_plugin(member_string(object, "id"), member_string(object, "payload"), error);
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
	            "widget data: an action's type must be room, event, uri or plugin");
	return NULL;
}

/* one {"title": ..., ...} row of a list, key/value or links */
static LatticeWidgetItem *
item_from_json(
	JsonNode  *node,
	GError   **error
){
	static const gchar * const strings[] = { "title", "subtitle", "badge", "value", "icon", NULL };
	g_autoptr(LatticeWidgetItem) item = NULL;
	JsonObject *object;
	JsonNode *action;
	gdouble time;
	guint i;

	if (!JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: an item must be an object");
		return NULL;
	}
	object = json_node_get_object(node);
	for (i = 0; strings[i] != NULL; i++)
	{
		if (!check_string(member_string(object, strings[i]), strings[i], error))
			return NULL;
	}
	item = lattice_widget_item_new(member_string(object, "title"));
	lattice_widget_item_set_subtitle(item, member_string(object, "subtitle"));
	lattice_widget_item_set_badge(item, member_string(object, "badge"));
	lattice_widget_item_set_value(item, member_string(object, "value"));
	lattice_widget_item_set_icon(item, member_string(object, "icon"));
	/* seconds since 1970, or an ISO 8601 date ("2026-12-10T10:00:00Z") */
	if (member_number(object, "time", &time) && time > 0 && time < 1e12)
		lattice_widget_item_set_time(item, (gint64)time);
	else if (member_string(object, "time") != NULL && strlen(member_string(object, "time")) <= 64)
	{
		g_autoptr(GTimeZone) utc = g_time_zone_new_utc();
		g_autoptr(GDateTime) when = g_date_time_new_from_iso8601(member_string(object, "time"), utc);

		if (when != NULL)
			lattice_widget_item_set_time(item, g_date_time_to_unix(when));
	}
	action = json_object_get_member(object, "action");
	if (action != NULL && !JSON_NODE_HOLDS_NULL(action))
	{
		g_autoptr(LatticeWidgetAction) a = action_from_json(action, error);

		if (a == NULL)
			return NULL;
		lattice_widget_item_set_action(item, a);
	}
	return g_steal_pointer(&item);
}

/* the strings of a JSON array, cleaned, capped at @max (non-strings are "") */
static GStrv
strings_from_json(
	JsonArray  *array,
	guint       max,
	const gchar *what,
	GError    **error
){
	GStrvBuilder *builder = g_strv_builder_new();
	GStrv result;
	guint n = array != NULL ? json_array_get_length(array) : 0;
	guint i;

	if (n > max)
	{
		g_strv_builder_unref(builder);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u %s", max, what);
		return NULL;
	}
	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		const gchar *s = "";
		g_autofree gchar *number = NULL;

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			s = json_node_get_string(node);
		else if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_INT64)
			s = number = g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
		else if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_DOUBLE)
			s = number = g_strdup_printf("%g", json_node_get_double(node));
		if (!check_string(s, what, error))
		{
			g_strv_builder_unref(builder);
			return NULL;
		}
		g_strv_builder_add(builder, s);
	}
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

/* the kind from its JSON spelling, or -1 */
static gint
kind_from_string(
	const gchar *name
){
	guint i;

	for (i = 0; name != NULL && kind_names[i] != NULL; i++)
	{
		if (strcmp(kind_names[i], name) == 0)
			return (gint)i;
	}
	return -1;
}

/* fills @self (list, key_value or links) from "items" */
static gboolean
items_from_json(
	LatticeWidgetData  *self,
	JsonObject         *object,
	GError            **error
){
	JsonArray *items = member_array(object, "items");
	guint n = items != NULL ? json_array_get_length(items) : 0;
	guint i;

	if (n > LATTICE_WIDGET_DATA_MAX_ITEMS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u items",
		            LATTICE_WIDGET_DATA_MAX_ITEMS);
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetItem) item = item_from_json(json_array_get_element(items, i), error);

		if (item == NULL)
			return FALSE;
		lattice_widget_data_add_item(self, item);
	}
	return TRUE;
}

/* fills table data from "rows" (arrays of cells) and "row_actions" */
static gboolean
rows_from_json(
	LatticeWidgetData  *self,
	JsonObject         *object,
	GError            **error
){
	JsonArray *rows = member_array(object, "rows");
	JsonArray *actions = member_array(object, "row_actions");
	guint n = rows != NULL ? json_array_get_length(rows) : 0;
	guint i;

	if (n > LATTICE_WIDGET_DATA_MAX_ITEMS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u rows",
		            LATTICE_WIDGET_DATA_MAX_ITEMS);
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(rows, i);
		g_auto(GStrv) cells = NULL;
		g_autoptr(LatticeWidgetAction) action = NULL;

		if (!JSON_NODE_HOLDS_ARRAY(node))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: a row must be an array");
			return FALSE;
		}
		cells = strings_from_json(json_node_get_array(node), LATTICE_WIDGET_DATA_MAX_COLUMNS, "cells", error);
		if (cells == NULL)
			return FALSE;
		if (actions != NULL && i < json_array_get_length(actions))
		{
			JsonNode *a = json_array_get_element(actions, i);

			if (!JSON_NODE_HOLDS_NULL(a))
			{
				action = action_from_json(a, error);
				if (action == NULL)
					return FALSE;
			}
		}
		lattice_widget_data_add_row(self, (const gchar * const *)cells, action);
	}
	return TRUE;
}

/* fills chart data from "series": [{"name": ..., "values": [...]}] */
static gboolean
series_from_json(
	LatticeWidgetData  *self,
	JsonObject         *object,
	GError            **error
){
	JsonArray *series = member_array(object, "series");
	guint n = series != NULL ? json_array_get_length(series) : 0;
	guint i;

	if (n > LATTICE_WIDGET_DATA_MAX_SERIES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u series",
		            LATTICE_WIDGET_DATA_MAX_SERIES);
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(series, i);
		g_autoptr(GArray) values = NULL;
		JsonObject *s;
		JsonArray *list;
		guint count;
		guint j;

		if (!JSON_NODE_HOLDS_OBJECT(node))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: a series must be an object");
			return FALSE;
		}
		s = json_node_get_object(node);
		if (!check_string(member_string(s, "name"), "series name", error))
			return FALSE;
		list = member_array(s, "values");
		count = list != NULL ? json_array_get_length(list) : 0;
		if (count > LATTICE_WIDGET_DATA_MAX_ITEMS)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u values",
			            LATTICE_WIDGET_DATA_MAX_ITEMS);
			return FALSE;
		}
		values = g_array_sized_new(FALSE, TRUE, sizeof(gdouble), count);
		for (j = 0; j < count; j++)
		{
			JsonNode *v = json_array_get_element(list, j);
			gdouble d = 0;

			if (JSON_NODE_HOLDS_VALUE(v) && json_node_get_value_type(v) == G_TYPE_INT64)
				d = (gdouble)json_node_get_int(v);
			else if (JSON_NODE_HOLDS_VALUE(v) && json_node_get_value_type(v) == G_TYPE_DOUBLE)
				d = json_node_get_double(v);
			g_array_append_val(values, d);
		}
		lattice_widget_data_add_series(self, member_string(s, "name"), (const gdouble *)values->data, values->len);
	}
	return TRUE;
}

/**
 * lattice_widget_data_new_from_json:
 * @json: (array length=length) (element-type guint8): the data as JSON
 * @length: its length in bytes, or -1 if NUL-terminated
 * @error: return location for a #GError, or %NULL
 *
 * Reads a widget's data from untrusted JSON (a plugin's).  The format,
 * with every limit, is in docs/widgets/plugin-widgets.org:
 *
 * |[
 * {"kind": "list", "items": [{"title": "Fix the build", "subtitle": "#12",
 *   "badge": "open", "icon": "bug-symbolic", "time": 1765000000,
 *   "action": {"type": "uri", "uri": "https://gitlab.com/a/b/-/issues/12"}}],
 *  "footer": "3 more"}
 * ]|
 *
 * Anything outside the format or its limits is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the data, or %NULL on error
 */
LatticeWidgetData *
lattice_widget_data_new_from_json(
	const gchar  *json,
	gssize        length,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(LatticeWidgetData) self = NULL;
	g_autoptr(GError) local = NULL;
	g_auto(GStrv) strings = NULL;
	JsonObject *object;
	JsonNode *root;
	const gchar *text;
	gsize len;
	gdouble number;
	gint kind;

	/* bounded, valid UTF-8, shallow enough for the parser */
	if (json == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: no data");
		return NULL;
	}
	len = length < 0 ? strlen(json) : (gsize)length;
	if (len > LATTICE_WIDGET_DATA_JSON_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: more than %u bytes",
		            LATTICE_WIDGET_DATA_JSON_MAX);
		return NULL;
	}
	if (!g_utf8_validate(json, (gssize)len, NULL) || memchr(json, '\0', len) != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: not UTF-8 text");
		return NULL;
	}
	if (!nesting_ok(json, len, LATTICE_WIDGET_DATA_MAX_DEPTH))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: nested deeper than %u",
		            LATTICE_WIDGET_DATA_MAX_DEPTH);
		return NULL;
	}

	/* an object with a known "kind" */
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: not JSON (%s)", local->message);
		return NULL;
	}
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "widget data: must be a JSON object");
		return NULL;
	}
	object = json_node_get_object(root);
	kind = kind_from_string(member_string(object, "kind"));
	if (kind < 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "widget data: \"kind\" must be text, stat, list, table, chart, progress, key_value, links, "
		            "empty or error");
		return NULL;
	}
	text = member_string(object, "text");
	if (!check_string(text, "text", error) || !check_string(member_string(object, "footer"), "footer", error))
		return NULL;

	/* the kind's own fields */
	switch ((LatticeWidgetDataKind)kind)
	{
	case LATTICE_WIDGET_DATA_TEXT:
		self = lattice_widget_data_new_text(text);
		break;
	case LATTICE_WIDGET_DATA_EMPTY:
		self = lattice_widget_data_new_empty(text);
		break;
	case LATTICE_WIDGET_DATA_ERROR:
		self = lattice_widget_data_new_error(text);
		break;
	case LATTICE_WIDGET_DATA_STAT:
	{
		const gchar *trend = member_string(object, "trend");
		const gchar *value = member_string(object, "value");
		g_autofree gchar *numeric = NULL;

		if (value == NULL && member_number(object, "value", &number))
			value = numeric = g_strdup_printf("%g", number);
		if (!check_string(value, "value", error) || !check_string(member_string(object, "label"), "label", error) ||
		    !check_string(member_string(object, "delta"), "delta", error))
			return NULL;
		self = lattice_widget_data_new_stat(value, member_string(object, "label"), member_string(object, "delta"),
		                                    g_strcmp0(trend, "up") == 0 ? 1 : g_strcmp0(trend, "down") == 0 ? -1 : 0);
		break;
	}
	case LATTICE_WIDGET_DATA_LIST:
	case LATTICE_WIDGET_DATA_KEY_VALUE:
	case LATTICE_WIDGET_DATA_LINKS:
		self = lattice_widget_data_new_list((LatticeWidgetDataKind)kind);
		if (!items_from_json(self, object, error))
			return NULL;
		break;
	case LATTICE_WIDGET_DATA_TABLE:
		strings = strings_from_json(member_array(object, "columns"), LATTICE_WIDGET_DATA_MAX_COLUMNS, "columns", error);
		if (strings == NULL)
			return NULL;
		self = lattice_widget_data_new_table((const gchar * const *)strings);
		if (!rows_from_json(self, object, error))
			return NULL;
		break;
	case LATTICE_WIDGET_DATA_CHART:
		strings = strings_from_json(member_array(object, "labels"), LATTICE_WIDGET_DATA_MAX_ITEMS, "labels", error);
		if (strings == NULL)
			return NULL;
		self = lattice_widget_data_new_chart(member_string(object, "chart"), (const gchar * const *)strings);
		if (!series_from_json(self, object, error))
			return NULL;
		break;
	case LATTICE_WIDGET_DATA_PROGRESS:
		if (!member_number(object, "value", &number))
			number = 0;
		if (!check_string(member_string(object, "label"), "label", error))
			return NULL;
		self = lattice_widget_data_new_progress(number, member_string(object, "label"));
		break;
	default:
		g_assert_not_reached();
	}
	lattice_widget_data_set_footer(self, member_string(object, "footer"));
	return g_steal_pointer(&self);
}

/* ── from a search result ────────────────────────────────────────────── */

/* the action for a result row: its message, its room, or none */
static LatticeWidgetAction *
row_action(
	LatticeQueryResult *result,
	guint               row
){
	const gchar *room = lattice_query_result_get_row_room_id(result, row);
	const gchar *event = lattice_query_result_get_row_event_id(result, row);

	if (room != NULL && event != NULL)
		return lattice_widget_action_new_open_event(room, event, NULL);
	if (room != NULL)
		return lattice_widget_action_new_open_room(room, NULL);
	return NULL;
}

/* the result's own chart as chart data; NULL when it asked for none */
static LatticeWidgetData *
chart_from_result(
	LatticeQueryResult *result
){
	const gchar * const *ys = lattice_query_result_get_chart_y(result);
	const gchar *xname = lattice_query_result_get_chart_x(result);
	g_autoptr(LatticeWidgetData) self = NULL;
	g_autoptr(GPtrArray) labels = NULL;
	guint n = MIN(lattice_query_result_get_n_rows(result), LATTICE_WIDGET_DATA_MAX_ITEMS);
	gint x = xname != NULL ? lattice_query_result_find_column(result, xname) : -1;
	guint r;
	guint s;

	if (ys == NULL || ys[0] == NULL)
		return NULL;
	labels = g_ptr_array_new_with_free_func(g_free);
	for (r = 0; r < n; r++)
		g_ptr_array_add(labels, x >= 0 ? g_strdup(lattice_query_result_get_cell(result, r, (guint)x))
		                               : g_strdup_printf("%u", r + 1));
	g_ptr_array_add(labels, NULL);
	self = lattice_widget_data_new_chart(lattice_query_result_get_chart_kind(result),
	                                     (const gchar * const *)labels->pdata);
	for (s = 0; ys[s] != NULL; s++)
	{
		g_autoptr(GArray) values = g_array_sized_new(FALSE, TRUE, sizeof(gdouble), n);
		gint y = lattice_query_result_find_column(result, ys[s]);

		if (y < 0)
			continue;
		for (r = 0; r < n; r++)
		{
			gdouble v = 0;

			lattice_query_result_get_number(result, r, (guint)y, &v);
			g_array_append_val(values, v);
		}
		lattice_widget_data_add_series(self, ys[s], (const gdouble *)values->data, values->len);
	}
	return self->series->len > 0 ? g_steal_pointer(&self) : NULL;
}

/**
 * lattice_widget_data_new_from_query_result:
 * @result: a search result
 * @display: (nullable): "auto" (or %NULL), "table", "chart", "stat" or
 *   "list"
 *
 * A search result as widget data.  "auto" picks the chart the query asked
 * for (`| chart …`), a big number for a one-cell answer, and a table
 * otherwise.  "list" uses the first column as the title and the second as
 * the subtitle.  Rows that carry a room (and message) open it.  At most
 * %LATTICE_WIDGET_DATA_MAX_ITEMS rows are kept; the footer says how many
 * more there were.
 *
 * Returns: (transfer full): the data
 */
LatticeWidgetData *
lattice_widget_data_new_from_query_result(
	LatticeQueryResult *result,
	const gchar        *display
){
	g_autoptr(LatticeWidgetData) self = NULL;
	guint n_rows;
	guint n_cols;
	guint n;
	guint r;
	guint c;

	g_return_val_if_fail(LATTICE_IS_QUERY_RESULT(result), NULL);
	n_rows = lattice_query_result_get_n_rows(result);
	n_cols = lattice_query_result_get_n_columns(result);
	n = MIN(n_rows, LATTICE_WIDGET_DATA_MAX_ITEMS);
	if (display == NULL)
		display = "auto";

	if (n_rows == 0 || n_cols == 0)
		return lattice_widget_data_new_empty("No results");

	/* a chart, when the query drew one (or the user asked) */
	if (g_strcmp0(display, "chart") == 0 || (g_strcmp0(display, "auto") == 0 &&
	                                         lattice_query_result_get_chart_kind(result) != NULL))
	{
		self = chart_from_result(result);
		if (self != NULL)
			goto done;
	}

	/* one number: a stat */
	if (g_strcmp0(display, "stat") == 0 || (g_strcmp0(display, "auto") == 0 && n_rows == 1 && n_cols == 1))
	{
		self = lattice_widget_data_new_stat(lattice_query_result_get_cell(result, 0, n_cols - 1),
		                                    lattice_query_result_get_column_name(result, n_cols - 1), NULL, 0);
		goto done;
	}

	/* a list: title, subtitle */
	if (g_strcmp0(display, "list") == 0)
	{
		self = lattice_widget_data_new_list(LATTICE_WIDGET_DATA_LIST);
		for (r = 0; r < n; r++)
		{
			g_autoptr(LatticeWidgetItem) item = lattice_widget_item_new(lattice_query_result_get_cell(result, r, 0));
			g_autoptr(LatticeWidgetAction) action = row_action(result, r);

			if (n_cols > 1)
				lattice_widget_item_set_subtitle(item, lattice_query_result_get_cell(result, r, 1));
			lattice_widget_item_set_action(item, action);
			lattice_widget_data_add_item(self, item);
		}
		goto done;
	}

	/* a table, the default */
	{
		g_autoptr(GPtrArray) columns = g_ptr_array_new();

		for (c = 0; c < n_cols && c < LATTICE_WIDGET_DATA_MAX_COLUMNS; c++)
			g_ptr_array_add(columns, (gpointer)lattice_query_result_get_column_name(result, c));
		g_ptr_array_add(columns, NULL);
		self = lattice_widget_data_new_table((const gchar * const *)columns->pdata);
		for (r = 0; r < n; r++)
		{
			g_autoptr(GPtrArray) cells = g_ptr_array_new();
			g_autoptr(LatticeWidgetAction) action = row_action(result, r);

			for (c = 0; c < self->columns->len; c++)
				g_ptr_array_add(cells, (gpointer)lattice_query_result_get_cell(result, r, c));
			g_ptr_array_add(cells, NULL);
			lattice_widget_data_add_row(self, (const gchar * const *)cells->pdata, action);
		}
	}

done:
	if (n_rows > n)
	{
		g_autofree gchar *footer = g_strdup_printf("%u more rows", n_rows - n);

		lattice_widget_data_set_footer(self, footer);
	}
	else if (lattice_query_result_get_warning(result) != NULL)
		lattice_widget_data_set_footer(self, lattice_query_result_get_warning(result));
	return g_steal_pointer(&self);
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * lattice_widget_data_get_kind:
 * @self: a #LatticeWidgetData
 *
 * Returns: the shape of the data
 */
LatticeWidgetDataKind
lattice_widget_data_get_kind(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), LATTICE_WIDGET_DATA_ERROR);
	return self->kind;
}

/**
 * lattice_widget_data_get_text:
 * @self: a #LatticeWidgetData
 *
 * The body of text data, the message of empty and error data, the value
 * of stat data and the label of progress data.
 *
 * Returns: (nullable): the text
 */
const gchar *
lattice_widget_data_get_text(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return self->text;
}

/**
 * lattice_widget_data_get_footer:
 * @self: a #LatticeWidgetData
 *
 * Returns: (nullable): the small caption under the content
 */
const gchar *
lattice_widget_data_get_footer(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return self->footer;
}

/**
 * lattice_widget_data_get_stat_label:
 * @self: stat data
 *
 * Returns: (nullable): what the number counts
 */
const gchar *
lattice_widget_data_get_stat_label(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return self->stat_label;
}

/**
 * lattice_widget_data_get_stat_delta:
 * @self: stat data
 *
 * Returns: (nullable): the change shown beside the number
 */
const gchar *
lattice_widget_data_get_stat_delta(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return self->stat_delta;
}

/**
 * lattice_widget_data_get_stat_trend:
 * @self: stat data
 *
 * Returns: -1 down, 0 flat, 1 up
 */
gint
lattice_widget_data_get_stat_trend(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->stat_trend;
}

/**
 * lattice_widget_data_get_n_items:
 * @self: list, key/value or links data
 *
 * Returns: how many rows
 */
guint
lattice_widget_data_get_n_items(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->items->len;
}

/**
 * lattice_widget_data_get_item:
 * @self: list, key/value or links data
 * @index: a row
 *
 * Returns: (transfer none) (nullable): the row, or %NULL out of range
 */
LatticeWidgetItem *
lattice_widget_data_get_item(
	LatticeWidgetData *self,
	guint              index
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return index < self->items->len ? g_ptr_array_index(self->items, index) : NULL;
}

/**
 * lattice_widget_data_get_n_columns:
 * @self: table data
 *
 * Returns: how many columns
 */
guint
lattice_widget_data_get_n_columns(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->columns->len;
}

/**
 * lattice_widget_data_get_column:
 * @self: table data
 * @column: a column
 *
 * Returns: (nullable): the column's name, or %NULL out of range
 */
const gchar *
lattice_widget_data_get_column(
	LatticeWidgetData *self,
	guint              column
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return column < self->columns->len ? g_ptr_array_index(self->columns, column) : NULL;
}

/**
 * lattice_widget_data_get_n_rows:
 * @self: table data
 *
 * Returns: how many rows
 */
guint
lattice_widget_data_get_n_rows(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->rows->len;
}

/**
 * lattice_widget_data_get_cell:
 * @self: table data
 * @row: a row
 * @column: a column
 *
 * Returns: (nullable): the cell, or %NULL out of range
 */
const gchar *
lattice_widget_data_get_cell(
	LatticeWidgetData *self,
	guint              row,
	guint              column
){
	GPtrArray *cells;

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	if (row >= self->rows->len)
		return NULL;
	cells = g_ptr_array_index(self->rows, row);
	return column < cells->len ? g_ptr_array_index(cells, column) : NULL;
}

/**
 * lattice_widget_data_get_row_action:
 * @self: table data
 * @row: a row
 *
 * Returns: (transfer none) (nullable): what activating the row does
 */
LatticeWidgetAction *
lattice_widget_data_get_row_action(
	LatticeWidgetData *self,
	guint              row
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return row < self->row_actions->len ? g_ptr_array_index(self->row_actions, row) : NULL;
}

/**
 * lattice_widget_data_get_chart_kind:
 * @self: chart data
 *
 * Returns: (nullable): "bar", "hbar" or "line"
 */
const gchar *
lattice_widget_data_get_chart_kind(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return self->chart_kind;
}

/**
 * lattice_widget_data_get_n_labels:
 * @self: chart data
 *
 * Returns: how many points each series has
 */
guint
lattice_widget_data_get_n_labels(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->labels->len;
}

/**
 * lattice_widget_data_get_label:
 * @self: chart data
 * @index: a point
 *
 * Returns: (nullable): the point's label, or %NULL out of range
 */
const gchar *
lattice_widget_data_get_label(
	LatticeWidgetData *self,
	guint              index
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return index < self->labels->len ? g_ptr_array_index(self->labels, index) : NULL;
}

/**
 * lattice_widget_data_get_n_series:
 * @self: chart data
 *
 * Returns: how many series
 */
guint
lattice_widget_data_get_n_series(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->series->len;
}

/**
 * lattice_widget_data_get_series_name:
 * @self: chart data
 * @series: a series
 *
 * Returns: (nullable): the series' name, or %NULL out of range
 */
const gchar *
lattice_widget_data_get_series_name(
	LatticeWidgetData *self,
	guint              series
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	return series < self->series->len ? ((Series *)g_ptr_array_index(self->series, series))->name : NULL;
}

/**
 * lattice_widget_data_get_value:
 * @self: chart data
 * @series: a series
 * @index: a point
 *
 * Returns: the value, or 0 out of range
 */
gdouble
lattice_widget_data_get_value(
	LatticeWidgetData *self,
	guint              series,
	guint              index
){
	Series *s;

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	if (series >= self->series->len)
		return 0;
	s = g_ptr_array_index(self->series, series);
	return index < s->values->len ? g_array_index(s->values, gdouble, index) : 0;
}

/**
 * lattice_widget_data_get_fraction:
 * @self: progress data
 *
 * Returns: how far along, from 0 to 1
 */
gdouble
lattice_widget_data_get_fraction(
	LatticeWidgetData *self
){
	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), 0);
	return self->fraction;
}

/* ── as text (the terminal) ──────────────────────────────────────────── */

/* how many terminal cells @text takes (wide characters count two) */
static guint
text_width(
	const gchar *text
){
	const gchar *p;
	guint width = 0;

	for (p = text != NULL ? text : ""; *p != '\0'; p = g_utf8_next_char(p))
		width += g_unichar_iswide(g_utf8_get_char(p)) ? 2 : 1;
	return width;
}

/* appends @text cut (with …) or padded with spaces to exactly @width cells */
static void
append_fitted(
	GString     *out,
	const gchar *text,
	guint        width
){
	const gchar *p;
	guint used = 0;
	gboolean cut = text_width(text) > width;

	for (p = text != NULL ? text : ""; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		guint w = g_unichar_iswide(c) ? 2 : 1;

		if (used + w > width - (cut ? 1 : 0))
			break;
		g_string_append_unichar(out, c);
		used += w;
	}
	if (cut && used < width)
	{
		g_string_append(out, "\xe2\x80\xa6");  /* … */
		used++;
	}
	while (used++ < width)
		g_string_append_c(out, ' ');
}

/* appends one fitted line; FALSE once @height lines are used */
static gboolean
add_line(
	GString     *out,
	guint       *lines,
	guint        height,
	const gchar *text,
	guint        width
){
	if (*lines >= height)
		return FALSE;
	append_fitted(out, text, width);
	g_string_append_c(out, '\n');
	(*lines)++;
	return TRUE;
}

/* the rows of a list, key/value or links widget */
static void
render_items(
	LatticeWidgetData *self,
	GString           *out,
	guint             *lines,
	guint              width,
	guint              height
){
	guint i;

	for (i = 0; i < self->items->len; i++)
	{
		LatticeWidgetItem *item = g_ptr_array_index(self->items, i);
		g_autofree gchar *line = NULL;

		if (self->kind == LATTICE_WIDGET_DATA_KEY_VALUE)
			line = g_strdup_printf("%s: %s", item->title, item->value != NULL ? item->value : "");
		else if (item->badge != NULL && item->badge[0] != '\0')
			line = g_strdup_printf("\xe2\x80\xa2 %s [%s]", item->title, item->badge);  /* • */
		else
			line = g_strdup_printf("\xe2\x80\xa2 %s", item->title);
		if (!add_line(out, lines, height, line, width))
			return;
		if (self->kind == LATTICE_WIDGET_DATA_LIST && item->subtitle != NULL && item->subtitle[0] != '\0')
		{
			g_autofree gchar *sub = g_strdup_printf("  %s", item->subtitle);

			if (!add_line(out, lines, height, sub, width))
				return;
		}
	}
}

/* a table, columns sharing the width evenly */
static void
render_table(
	LatticeWidgetData *self,
	GString           *out,
	guint             *lines,
	guint              width,
	guint              height
){
	guint n_cols = MAX(self->columns->len, 1);
	guint col_width = width > n_cols ? (width - (n_cols - 1)) / n_cols : 1;
	g_autoptr(GString) line = g_string_new(NULL);
	guint r;
	guint c;

	if (col_width == 0)
		col_width = 1;
	for (c = 0; c < self->columns->len; c++)
	{
		if (c > 0)
			g_string_append_c(line, ' ');
		append_fitted(line, g_ptr_array_index(self->columns, c), col_width);
	}
	if (!add_line(out, lines, height, line->str, width))
		return;
	for (r = 0; r < self->rows->len; r++)
	{
		GPtrArray *cells = g_ptr_array_index(self->rows, r);

		g_string_truncate(line, 0);
		for (c = 0; c < cells->len; c++)
		{
			if (c > 0)
				g_string_append_c(line, ' ');
			append_fitted(line, g_ptr_array_index(cells, c), col_width);
		}
		if (!add_line(out, lines, height, line->str, width))
			return;
	}
}

/* a chart as horizontal bars of its first series */
static void
render_chart(
	LatticeWidgetData *self,
	GString           *out,
	guint             *lines,
	guint              width,
	guint              height
){
	Series *s;
	gdouble max = 0;
	guint label_width = 1;
	guint bar_space;
	guint i;

	if (self->series->len == 0)
		return;
	s = g_ptr_array_index(self->series, 0);
	for (i = 0; i < s->values->len; i++)
	{
		max = MAX(max, g_array_index(s->values, gdouble, i));
		label_width = MAX(label_width, text_width(g_ptr_array_index(self->labels, i)));
	}
	label_width = MIN(label_width, MAX(width / 3, 1));
	bar_space = width > label_width + 12 ? width - label_width - 12 : 1;
	for (i = 0; i < s->values->len; i++)
	{
		g_autoptr(GString) line = g_string_new(NULL);
		gdouble v = g_array_index(s->values, gdouble, i);
		guint len = max > 0 && v > 0 ? (guint)((v / max) * (gdouble)bar_space + 0.5) : 0;
		guint j;

		append_fitted(line, g_ptr_array_index(self->labels, i), label_width);
		g_string_append(line, " \xe2\x94\x82");  /* │ */
		for (j = 0; j < len; j++)
			g_string_append(line, "\xe2\x96\x88");  /* █ */
		g_string_append_printf(line, " %g", v);
		if (!add_line(out, lines, height, line->str, width))
			return;
	}
}

/**
 * lattice_widget_data_render_text:
 * @self: a #LatticeWidgetData
 * @width: the cells available per line (at least 4)
 * @height: the most lines (at least 1)
 *
 * The data drawn as plain text for a terminal: every line exactly @width
 * cells (cut with … or padded), at most @height lines, each ending in a
 * newline.  Lists are bullets, tables are columns, charts are horizontal
 * bars of the first series, progress is a bar.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_widget_data_render_text(
	LatticeWidgetData *self,
	guint              width,
	guint              height
){
	GString *out;
	guint lines = 0;

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	width = MAX(width, 4);
	height = MAX(height, 1);
	out = g_string_new(NULL);

	switch (self->kind)
	{
	case LATTICE_WIDGET_DATA_TEXT:
	case LATTICE_WIDGET_DATA_EMPTY:
	case LATTICE_WIDGET_DATA_ERROR:
	{
		g_auto(GStrv) paragraphs = g_strsplit(self->text != NULL ? self->text : "", "\n", -1);
		guint i;

		for (i = 0; paragraphs[i] != NULL; i++)
		{
			const gchar *p = paragraphs[i];

			/* wrap each paragraph at @width cells */
			do
			{
				GString *chunk = g_string_new(NULL);
				guint used = 0;
				gboolean more;

				while (*p != '\0')
				{
					gunichar c = g_utf8_get_char(p);
					guint w = g_unichar_iswide(c) ? 2 : 1;

					if (used + w > width)
						break;
					g_string_append_unichar(chunk, c == '\t' ? ' ' : c);
					used += w;
					p = g_utf8_next_char(p);
				}
				more = add_line(out, &lines, height, chunk->str, width);
				g_string_free(chunk, TRUE);
				if (!more)
					goto done;
			} while (*p != '\0');
		}
		break;
	}
	case LATTICE_WIDGET_DATA_STAT:
	{
		g_autofree gchar *line = NULL;

		line = g_strdup_printf("%s%s%s%s", self->text, self->stat_delta != NULL ? " " : "",
		                       self->stat_delta != NULL ? self->stat_delta : "",
		                       self->stat_trend > 0 ? " \xe2\x96\xb2" : self->stat_trend < 0 ? " \xe2\x96\xbc" : "");
		if (add_line(out, &lines, height, line, width) && self->stat_label != NULL)
			add_line(out, &lines, height, self->stat_label, width);
		break;
	}
	case LATTICE_WIDGET_DATA_LIST:
	case LATTICE_WIDGET_DATA_KEY_VALUE:
	case LATTICE_WIDGET_DATA_LINKS:
		render_items(self, out, &lines, width, height);
		break;
	case LATTICE_WIDGET_DATA_TABLE:
		render_table(self, out, &lines, width, height);
		break;
	case LATTICE_WIDGET_DATA_CHART:
		render_chart(self, out, &lines, width, height);
		break;
	case LATTICE_WIDGET_DATA_PROGRESS:
	{
		g_autoptr(GString) bar = g_string_new(NULL);
		guint bar_width = width > 8 ? width - 7 : 1;
		guint filled = (guint)(self->fraction * (gdouble)bar_width + 0.5);
		guint i;

		for (i = 0; i < bar_width; i++)
			g_string_append(bar, i < filled ? "\xe2\x96\x88" : "\xe2\x96\x91");  /* █ ░ */
		g_string_append_printf(bar, " %3.0f%%", self->fraction * 100.0);
		if (add_line(out, &lines, height, bar->str, width) && self->text != NULL && self->text[0] != '\0')
			add_line(out, &lines, height, self->text, width);
		break;
	}
	default:
		break;
	}
	if (self->footer != NULL && self->footer[0] != '\0')
		add_line(out, &lines, height, self->footer, width);
done:
	return g_string_free(out, FALSE);
}

/* ── SVG charts for a web page ───────────────────────────────────────── */

/* the chart's inner margins, in viewBox units */
#define SVG_MARGIN_LEFT   (44)
#define SVG_MARGIN_RIGHT  (8)
#define SVG_MARGIN_TOP    (8)
#define SVG_MARGIN_BOTTOM (22)

/* the most characters of a label drawn under a bar (the title has all) */
#define SVG_LABEL_CHARS   (12)

/* a horizontal chart's labels sit left of the bars: a wider margin */
#define SVG_HBAR_LEFT     (120)
#define SVG_HBAR_CHARS    (16)

/* a coordinate as an integer: printf's %f would follow the locale */
#define SVG_N(v) ((gint)lround(v))

/* a value a chart can draw: NaN and infinities count as zero */
static gdouble
svg_value(
	LatticeWidgetData *self,
	guint              series,
	guint              index
){
	gdouble v = lattice_widget_data_get_value(self, series, index);

	return isfinite(v) ? v : 0.0;
}

/*
 * svg_text:
 *
 * Appends @text escaped for SVG character data (g_markup_escape_text():
 * &, <, >, ' and " become entities), cut to @max_chars characters with
 * an ellipsis when @max_chars is not 0.  Untrusted labels reach the
 * markup only through here.
 */
static void
svg_text(
	GString     *svg,
	const gchar *text,
	guint        max_chars
){
	g_autofree gchar *cut = NULL;
	g_autofree gchar *escaped = NULL;

	if (text == NULL)
		return;
	if (!g_utf8_validate(text, -1, NULL))
		text = "\xef\xbf\xbd";
	if (max_chars > 0 && g_utf8_strlen(text, -1) > (glong)max_chars)
	{
		g_autofree gchar *head = g_utf8_substring(text, 0, max_chars - 1);

		cut = g_strconcat(head, "\xe2\x80\xa6", NULL);
		text = cut;
	}
	escaped = g_markup_escape_text(text, -1);
	g_string_append(svg, escaped);
}

/* "<title>@label: @series @value</title>", the tooltip of one mark */
static void
svg_title(
	GString     *svg,
	const gchar *label,
	const gchar *series,
	gdouble      value
){
	gchar number[G_ASCII_DTOSTR_BUF_SIZE];

	g_string_append(svg, "<title>");
	svg_text(svg, label, 0);
	if (series != NULL && *series != '\0')
	{
		g_string_append(svg, " \xc2\xb7 ");
		svg_text(svg, series, 0);
	}
	g_string_append_printf(svg, ": %s</title>", g_ascii_formatd(number, sizeof number, "%g", value));
}

/**
 * lattice_widget_data_render_svg:
 * @self: chart or progress data
 * @width: the drawing's width in viewBox units (at least 200)
 * @height: its height in viewBox units (at least 80)
 *
 * The data drawn as SVG for a web page that forbids inline style (a
 * strict Content-Security-Policy): a chart's bars ("bar", "hbar") or
 * lines ("line") of every series, the zero line and the largest value
 * as an axis label, a label under each point; a progress bar.  Colours
 * are classes only (`series-0` … `series-7`, `axis`, `label`,
 * `progress-track`, `progress-fill`), for the page's stylesheet.
 *
 * Every attribute value is a number or one of those fixed names; every
 * label and series name is character data escaped with
 * g_markup_escape_text() (and repeated, uncut, in each mark's
 * `<title>`), so a hostile label can neither close the markup nor add an
 * attribute.  Non-finite values are drawn as 0.
 *
 * |[<!-- language="C" -->
 * const gchar *labels[] = { "Mon", "Tue", NULL };
 * const gdouble sent[] = { 3, 5 };
 * g_autoptr(LatticeWidgetData) chart = lattice_widget_data_new_chart ("bar", labels);
 * g_autofree gchar *svg = NULL;
 *
 * lattice_widget_data_add_series (chart, "sent", sent, 2);
 * svg = lattice_widget_data_render_svg (chart, 480, 200);
 * ]|
 *
 * Returns: (transfer full) (nullable): the markup (one `<svg>` element),
 *   or %NULL for data that is neither a chart nor progress
 */
gchar *
lattice_widget_data_render_svg(
	LatticeWidgetData *self,
	guint              width,
	guint              height
){
	GString *svg;
	guint n_labels;
	guint n_series;
	guint s;
	guint i;
	gdouble lo = 0.0;
	gdouble hi = 0.0;
	gdouble plot_w;
	gdouble plot_h;
	gboolean horizontal;
	gboolean line;
	gchar number[G_ASCII_DTOSTR_BUF_SIZE];

	g_return_val_if_fail(LATTICE_IS_WIDGET_DATA(self), NULL);
	width = CLAMP(width, 200, 4096);
	height = CLAMP(height, 80, 4096);

	/* progress: a track and its filled part */
	if (self->kind == LATTICE_WIDGET_DATA_PROGRESS)
	{
		gdouble fraction = isfinite(self->fraction) ? CLAMP(self->fraction, 0.0, 1.0) : 0.0;

		svg = g_string_new(NULL);
		g_string_append_printf(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" class=\"widget-chart progress\" "
		                            "viewBox=\"0 0 %u 16\" role=\"img\" aria-label=\"%d percent\">",
		                       width, SVG_N(fraction * 100.0));
		g_string_append_printf(svg, "<rect class=\"progress-track\" x=\"0\" y=\"0\" width=\"%u\" height=\"16\" "
		                            "rx=\"4\"/>", width);
		g_string_append_printf(svg, "<rect class=\"progress-fill\" x=\"0\" y=\"0\" width=\"%d\" height=\"16\" "
		                            "rx=\"4\"/></svg>", SVG_N(fraction * (gdouble)width));
		return g_string_free(svg, FALSE);
	}
	if (self->kind != LATTICE_WIDGET_DATA_CHART)
		return NULL;

	n_labels = lattice_widget_data_get_n_labels(self);
	n_series = MIN(lattice_widget_data_get_n_series(self), LATTICE_WIDGET_DATA_MAX_SERIES);
	horizontal = g_strcmp0(self->chart_kind, "hbar") == 0;
	line = g_strcmp0(self->chart_kind, "line") == 0;

	/* the value range always includes zero */
	for (s = 0; s < n_series; s++)
	{
		for (i = 0; i < n_labels; i++)
		{
			gdouble v = svg_value(self, s, i);

			lo = MIN(lo, v);
			hi = MAX(hi, v);
		}
	}
	if (hi - lo <= 0.0)
		hi = lo + 1.0;

	svg = g_string_new(NULL);
	g_string_append_printf(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" class=\"widget-chart %s\" "
	                            "viewBox=\"0 0 %u %u\" role=\"img\" aria-label=\"chart\">",
	                       horizontal ? "hbar" : line ? "line" : "bar", width, height);
	plot_w = (gdouble)(width - SVG_MARGIN_LEFT - SVG_MARGIN_RIGHT);
	plot_h = (gdouble)(height - SVG_MARGIN_TOP - SVG_MARGIN_BOTTOM);
	if (n_labels == 0 || n_series == 0)
	{
		g_string_append_printf(svg, "<text class=\"label\" x=\"%u\" y=\"%u\" text-anchor=\"middle\">no data</text>"
		                            "</svg>", width / 2, height / 2);
		return g_string_free(svg, FALSE);
	}

	if (horizontal)
	{
		/* one band per label, a bar per series in it, growing right */
		gdouble band = plot_h / (gdouble)n_labels;
		gdouble hbar_w = (gdouble)(width - SVG_HBAR_LEFT - SVG_MARGIN_RIGHT);
		gdouble bar = band * 0.8 / (gdouble)n_series;
		gdouble zero = SVG_HBAR_LEFT + (0.0 - lo) / (hi - lo) * hbar_w;

		for (i = 0; i < n_labels; i++)
		{
			gdouble top = SVG_MARGIN_TOP + band * (gdouble)i + band * 0.1;

			g_string_append_printf(svg, "<text class=\"label\" x=\"%u\" y=\"%d\" text-anchor=\"end\">",
			                       SVG_HBAR_LEFT - 4, SVG_N(top + band * 0.4 + 4.0));
			svg_text(svg, lattice_widget_data_get_label(self, i), SVG_HBAR_CHARS);
			g_string_append(svg, "</text>");
			for (s = 0; s < n_series; s++)
			{
				gdouble v = svg_value(self, s, i);
				gdouble x = SVG_HBAR_LEFT + (MIN(v, 0.0) - lo) / (hi - lo) * hbar_w;
				gdouble w = fabs(v) / (hi - lo) * hbar_w;

				g_string_append_printf(svg, "<rect class=\"series-%u\" x=\"%d\" y=\"%d\" width=\"%d\" "
				                            "height=\"%d\">", s, SVG_N(x), SVG_N(top + bar * (gdouble)s), SVG_N(w),
				                       SVG_N(MAX(bar - 1.0, 1.0)));
				svg_title(svg, lattice_widget_data_get_label(self, i), lattice_widget_data_get_series_name(self, s), v);
				g_string_append(svg, "</rect>");
			}
		}
		g_string_append_printf(svg, "<line class=\"axis\" x1=\"%d\" y1=\"%u\" x2=\"%d\" y2=\"%d\"/>", SVG_N(zero),
		                       SVG_MARGIN_TOP, SVG_N(zero), SVG_N(SVG_MARGIN_TOP + plot_h));
		g_string_append_printf(svg, "<text class=\"label\" x=\"%d\" y=\"%u\" text-anchor=\"end\">%s</text>",
		                       SVG_N(SVG_HBAR_LEFT + hbar_w), height - 6, g_ascii_formatd(number, sizeof number, "%g", hi));
	}
	else
	{
		/* one band per label along the bottom, values up */
		gdouble band = plot_w / (gdouble)n_labels;
		gdouble zero = SVG_MARGIN_TOP + plot_h - (0.0 - lo) / (hi - lo) * plot_h;

		for (s = 0; s < n_series; s++)
		{
			if (line)
			{
				/* a polyline through the points, and a dot with a title at each */
				g_string_append_printf(svg, "<polyline class=\"series-%u\" fill=\"none\" stroke-width=\"2\" points=\"", s);
				for (i = 0; i < n_labels; i++)
				{
					gdouble v = svg_value(self, s, i);

					g_string_append_printf(svg, "%s%d,%d", i > 0 ? " " : "",
					                       SVG_N(SVG_MARGIN_LEFT + band * ((gdouble)i + 0.5)),
					                       SVG_N(SVG_MARGIN_TOP + plot_h - (v - lo) / (hi - lo) * plot_h));
				}
				g_string_append(svg, "\"/>");
				for (i = 0; i < n_labels; i++)
				{
					gdouble v = svg_value(self, s, i);

					g_string_append_printf(svg, "<circle class=\"series-%u\" cx=\"%d\" cy=\"%d\" r=\"3\">", s,
					                       SVG_N(SVG_MARGIN_LEFT + band * ((gdouble)i + 0.5)),
					                       SVG_N(SVG_MARGIN_TOP + plot_h - (v - lo) / (hi - lo) * plot_h));
					svg_title(svg, lattice_widget_data_get_label(self, i),
					          lattice_widget_data_get_series_name(self, s), v);
					g_string_append(svg, "</circle>");
				}
				continue;
			}
			for (i = 0; i < n_labels; i++)
			{
				gdouble v = svg_value(self, s, i);
				gdouble bar = band * 0.8 / (gdouble)n_series;
				gdouble x = SVG_MARGIN_LEFT + band * (gdouble)i + band * 0.1 + bar * (gdouble)s;
				gdouble top = SVG_MARGIN_TOP + plot_h - (MAX(v, 0.0) - lo) / (hi - lo) * plot_h;
				gdouble h = fabs(v) / (hi - lo) * plot_h;

				g_string_append_printf(svg, "<rect class=\"series-%u\" x=\"%d\" y=\"%d\" width=\"%d\" "
				                            "height=\"%d\">", s, SVG_N(x), SVG_N(top), SVG_N(MAX(bar - 1.0, 1.0)), SVG_N(h));
				svg_title(svg, lattice_widget_data_get_label(self, i), lattice_widget_data_get_series_name(self, s), v);
				g_string_append(svg, "</rect>");
			}
		}
		/* the labels under the bands (every one, or every few when crowded) */
		{
			guint step = MAX(1, n_labels / MAX(1u, (guint)(plot_w / 48.0)));

			for (i = 0; i < n_labels; i += step)
			{
				g_string_append_printf(svg, "<text class=\"label\" x=\"%d\" y=\"%u\" text-anchor=\"middle\">",
				                       SVG_N(SVG_MARGIN_LEFT + band * ((gdouble)i + 0.5)), height - 6);
				svg_text(svg, lattice_widget_data_get_label(self, i), SVG_LABEL_CHARS);
				g_string_append(svg, "</text>");
			}
		}
		g_string_append_printf(svg, "<line class=\"axis\" x1=\"%u\" y1=\"%d\" x2=\"%d\" y2=\"%d\"/>",
		                       SVG_MARGIN_LEFT, SVG_N(zero), SVG_N(SVG_MARGIN_LEFT + plot_w), SVG_N(zero));
		g_string_append_printf(svg, "<text class=\"label\" x=\"%u\" y=\"%u\" text-anchor=\"end\">%s</text>",
		                       SVG_MARGIN_LEFT - 4, SVG_MARGIN_TOP + 10,
		                       g_ascii_formatd(number, sizeof number, "%g", hi));
	}
	g_string_append(svg, "</svg>");
	return g_string_free(svg, FALSE);
}
