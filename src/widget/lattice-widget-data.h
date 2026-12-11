/* lattice-widget-data.h - what a widget shows, as typed data
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_WIDGET_DATA_H
#define LATTICE_WIDGET_DATA_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "widget/lattice-widget-action.h"
#include "query/lattice-query-result.h"

G_BEGIN_DECLS

/* the largest JSON text lattice_widget_data_new_from_json() reads */
#define LATTICE_WIDGET_DATA_JSON_MAX (256 * 1024)

/* the most items (list, key_value, links), table rows or chart labels */
#define LATTICE_WIDGET_DATA_MAX_ITEMS (200)

/* the most table columns */
#define LATTICE_WIDGET_DATA_MAX_COLUMNS (16)

/* the most chart series */
#define LATTICE_WIDGET_DATA_MAX_SERIES (8)

/* the longest single string (a title, a cell, a text body) in bytes */
#define LATTICE_WIDGET_DATA_STRING_MAX (4096)

/* the deepest JSON nesting accepted */
#define LATTICE_WIDGET_DATA_MAX_DEPTH (16)

/**
 * LatticeWidgetDataKind:
 * @LATTICE_WIDGET_DATA_TEXT: a paragraph of plain text
 * @LATTICE_WIDGET_DATA_STAT: one big value with a label, a change and a
 *   trend
 * @LATTICE_WIDGET_DATA_LIST: rows with a title, subtitle, icon, badge,
 *   time and action
 * @LATTICE_WIDGET_DATA_TABLE: columns and rows of cells
 * @LATTICE_WIDGET_DATA_CHART: labelled series of numbers (bar, hbar, line)
 * @LATTICE_WIDGET_DATA_PROGRESS: a fraction from 0 to 1 with a label
 * @LATTICE_WIDGET_DATA_KEY_VALUE: rows of name and value
 * @LATTICE_WIDGET_DATA_LINKS: rows that each open something
 * @LATTICE_WIDGET_DATA_EMPTY: nothing to show, with a message
 * @LATTICE_WIDGET_DATA_ERROR: the widget failed, with a message
 *
 * The shape of a widget's content.  Values are append-only.
 */
typedef enum
{
	LATTICE_WIDGET_DATA_TEXT,
	LATTICE_WIDGET_DATA_STAT,
	LATTICE_WIDGET_DATA_LIST,
	LATTICE_WIDGET_DATA_TABLE,
	LATTICE_WIDGET_DATA_CHART,
	LATTICE_WIDGET_DATA_PROGRESS,
	LATTICE_WIDGET_DATA_KEY_VALUE,
	LATTICE_WIDGET_DATA_LINKS,
	LATTICE_WIDGET_DATA_EMPTY,
	LATTICE_WIDGET_DATA_ERROR
} LatticeWidgetDataKind;

GType
lattice_widget_data_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_WIDGET_DATA_KIND (lattice_widget_data_kind_get_type ())

const gchar *
lattice_widget_data_kind_to_string(
	LatticeWidgetDataKind kind
);

/* ── LatticeWidgetItem ───────────────────────────────────────────────── */

#define LATTICE_TYPE_WIDGET_ITEM (lattice_widget_item_get_type ())

typedef struct _LatticeWidgetItem LatticeWidgetItem;

GType
lattice_widget_item_get_type(void) G_GNUC_CONST;

LatticeWidgetItem *
lattice_widget_item_new(
	const gchar *title
);

LatticeWidgetItem *
lattice_widget_item_ref(
	LatticeWidgetItem *self
);

void
lattice_widget_item_unref(
	LatticeWidgetItem *self
);

void
lattice_widget_item_set_subtitle(
	LatticeWidgetItem *self,
	const gchar       *subtitle
);

void
lattice_widget_item_set_icon(
	LatticeWidgetItem *self,
	const gchar       *icon
);

void
lattice_widget_item_set_badge(
	LatticeWidgetItem *self,
	const gchar       *badge
);

void
lattice_widget_item_set_value(
	LatticeWidgetItem *self,
	const gchar       *value
);

void
lattice_widget_item_set_time(
	LatticeWidgetItem *self,
	gint64             unix_seconds
);

void
lattice_widget_item_set_action(
	LatticeWidgetItem   *self,
	LatticeWidgetAction *action
);

const gchar *
lattice_widget_item_get_title(
	LatticeWidgetItem *self
);

const gchar *
lattice_widget_item_get_subtitle(
	LatticeWidgetItem *self
);

const gchar *
lattice_widget_item_get_icon(
	LatticeWidgetItem *self
);

const gchar *
lattice_widget_item_get_badge(
	LatticeWidgetItem *self
);

const gchar *
lattice_widget_item_get_value(
	LatticeWidgetItem *self
);

gint64
lattice_widget_item_get_time(
	LatticeWidgetItem *self
);

LatticeWidgetAction *
lattice_widget_item_get_action(
	LatticeWidgetItem *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeWidgetItem, lattice_widget_item_unref)

/* ── LatticeWidgetData ───────────────────────────────────────────────── */

#define LATTICE_TYPE_WIDGET_DATA (lattice_widget_data_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWidgetData, lattice_widget_data, LATTICE, WIDGET_DATA, GObject)

LatticeWidgetData *
lattice_widget_data_new_text(
	const gchar *text
);

LatticeWidgetData *
lattice_widget_data_new_empty(
	const gchar *message
);

LatticeWidgetData *
lattice_widget_data_new_error(
	const gchar *message
);

LatticeWidgetData *
lattice_widget_data_new_stat(
	const gchar *value,
	const gchar *label,
	const gchar *delta,
	gint         trend
);

LatticeWidgetData *
lattice_widget_data_new_list(
	LatticeWidgetDataKind kind
);

LatticeWidgetData *
lattice_widget_data_new_table(
	const gchar * const *columns
);

LatticeWidgetData *
lattice_widget_data_new_chart(
	const gchar         *chart_kind,
	const gchar * const *labels
);

LatticeWidgetData *
lattice_widget_data_new_progress(
	gdouble      fraction,
	const gchar *label
);

LatticeWidgetData *
lattice_widget_data_new_from_json(
	const gchar  *json,
	gssize        length,
	GError      **error
);

LatticeWidgetData *
lattice_widget_data_new_from_query_result(
	LatticeQueryResult *result,
	const gchar        *display
);

gboolean
lattice_widget_data_add_item(
	LatticeWidgetData *self,
	LatticeWidgetItem *item
);

gboolean
lattice_widget_data_add_row(
	LatticeWidgetData   *self,
	const gchar * const *cells,
	LatticeWidgetAction *action
);

gboolean
lattice_widget_data_add_series(
	LatticeWidgetData *self,
	const gchar       *name,
	const gdouble     *values,
	guint              n_values
);

void
lattice_widget_data_set_footer(
	LatticeWidgetData *self,
	const gchar       *footer
);

LatticeWidgetDataKind
lattice_widget_data_get_kind(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_text(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_footer(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_stat_label(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_stat_delta(
	LatticeWidgetData *self
);

gint
lattice_widget_data_get_stat_trend(
	LatticeWidgetData *self
);

guint
lattice_widget_data_get_n_items(
	LatticeWidgetData *self
);

LatticeWidgetItem *
lattice_widget_data_get_item(
	LatticeWidgetData *self,
	guint              index
);

guint
lattice_widget_data_get_n_columns(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_column(
	LatticeWidgetData *self,
	guint              column
);

guint
lattice_widget_data_get_n_rows(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_cell(
	LatticeWidgetData *self,
	guint              row,
	guint              column
);

LatticeWidgetAction *
lattice_widget_data_get_row_action(
	LatticeWidgetData *self,
	guint              row
);

const gchar *
lattice_widget_data_get_chart_kind(
	LatticeWidgetData *self
);

guint
lattice_widget_data_get_n_labels(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_label(
	LatticeWidgetData *self,
	guint              index
);

guint
lattice_widget_data_get_n_series(
	LatticeWidgetData *self
);

const gchar *
lattice_widget_data_get_series_name(
	LatticeWidgetData *self,
	guint              series
);

gdouble
lattice_widget_data_get_value(
	LatticeWidgetData *self,
	guint              series,
	guint              index
);

gdouble
lattice_widget_data_get_fraction(
	LatticeWidgetData *self
);

gchar *
lattice_widget_data_render_text(
	LatticeWidgetData *self,
	guint              width,
	guint              height
);

gchar *
lattice_widget_data_render_svg(
	LatticeWidgetData *self,
	guint              width,
	guint              height
);

G_END_DECLS

#endif /* LATTICE_WIDGET_DATA_H */
