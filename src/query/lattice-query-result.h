/* lattice-query-result.h - the answer to a search query, as a table
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QUERY_RESULT_H
#define LATTICE_QUERY_RESULT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_QUERY_RESULT (lattice_query_result_get_type ())

G_DECLARE_FINAL_TYPE(LatticeQueryResult, lattice_query_result, LATTICE, QUERY_RESULT, GObject)

guint
lattice_query_result_get_n_columns(
	LatticeQueryResult *self
);

const gchar *
lattice_query_result_get_column_name(
	LatticeQueryResult *self,
	guint               column
);

const gchar *
lattice_query_result_get_column_type(
	LatticeQueryResult *self,
	guint               column
);

gint
lattice_query_result_find_column(
	LatticeQueryResult *self,
	const gchar        *name
);

guint
lattice_query_result_get_n_rows(
	LatticeQueryResult *self
);

const gchar *
lattice_query_result_get_cell(
	LatticeQueryResult *self,
	guint               row,
	guint               column
);

gboolean
lattice_query_result_is_null(
	LatticeQueryResult *self,
	guint               row,
	guint               column
);

gboolean
lattice_query_result_get_number(
	LatticeQueryResult *self,
	guint               row,
	guint               column,
	gdouble            *value
);

const gchar *
lattice_query_result_get_row_room_id(
	LatticeQueryResult *self,
	guint               row
);

const gchar *
lattice_query_result_get_row_event_id(
	LatticeQueryResult *self,
	guint               row
);

const gchar *
lattice_query_result_get_warning(
	LatticeQueryResult *self
);

gint64
lattice_query_result_get_elapsed_ms(
	LatticeQueryResult *self
);

const gchar *
lattice_query_result_get_chart_kind(
	LatticeQueryResult *self
);

const gchar *
lattice_query_result_get_chart_x(
	LatticeQueryResult *self
);

const gchar * const *
lattice_query_result_get_chart_y(
	LatticeQueryResult *self
);

gchar *
lattice_query_result_to_text(
	LatticeQueryResult *self
);

gchar *
lattice_query_result_to_csv(
	LatticeQueryResult *self
);

gchar *
lattice_query_result_to_json(
	LatticeQueryResult *self
);

gchar *
lattice_query_result_render_chart_text(
	LatticeQueryResult *self,
	guint               width,
	guint               max_bars
);

G_END_DECLS

#endif /* LATTICE_QUERY_RESULT_H */
