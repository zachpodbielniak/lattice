/* lattice-query-pane.h - the query pane's state, shared by every frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QUERY_PANE_H
#define LATTICE_QUERY_PANE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include "query/lattice-query-engine.h"

G_BEGIN_DECLS

/**
 * LatticeQueryPaneState:
 * @LATTICE_QUERY_PANE_IDLE: nothing ran yet
 * @LATTICE_QUERY_PANE_RUNNING: a query runs
 * @LATTICE_QUERY_PANE_DONE: the result is there
 * @LATTICE_QUERY_PANE_ERROR: the query failed; the error says why
 *
 * What the query pane shows.
 */
typedef enum
{
	LATTICE_QUERY_PANE_IDLE,
	LATTICE_QUERY_PANE_RUNNING,
	LATTICE_QUERY_PANE_DONE,
	LATTICE_QUERY_PANE_ERROR
} LatticeQueryPaneState;

GType
lattice_query_pane_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_QUERY_PANE_STATE (lattice_query_pane_state_get_type ())

#define LATTICE_TYPE_QUERY_PANE (lattice_query_pane_get_type ())

G_DECLARE_FINAL_TYPE(LatticeQueryPane, lattice_query_pane, LATTICE, QUERY_PANE, GObject)

LatticeQueryPane *
lattice_query_pane_new(
	LatticeQueryEngine *engine
);

const gchar *
lattice_query_pane_get_text(
	LatticeQueryPane *self
);

void
lattice_query_pane_set_text(
	LatticeQueryPane *self,
	const gchar      *text
);

void
lattice_query_pane_run(
	LatticeQueryPane *self
);

void
lattice_query_pane_cancel(
	LatticeQueryPane *self
);

LatticeQueryPaneState
lattice_query_pane_get_state(
	LatticeQueryPane *self
);

LatticeQueryResult *
lattice_query_pane_get_result(
	LatticeQueryPane *self
);

const gchar *
lattice_query_pane_get_error(
	LatticeQueryPane *self
);

gchar *
lattice_query_pane_get_status(
	LatticeQueryPane *self
);

gint
lattice_query_pane_get_selected(
	LatticeQueryPane *self
);

void
lattice_query_pane_set_selected(
	LatticeQueryPane *self,
	gint              row
);

void
lattice_query_pane_move_selection(
	LatticeQueryPane *self,
	gint              delta
);

gboolean
lattice_query_pane_history_previous(
	LatticeQueryPane *self
);

gboolean
lattice_query_pane_history_next(
	LatticeQueryPane *self
);

gboolean
lattice_query_pane_save(
	LatticeQueryPane *self,
	const gchar      *name,
	GError          **error
);

gchar *
lattice_query_pane_copy_row(
	LatticeQueryPane *self,
	gint              row
);

G_END_DECLS

#endif /* LATTICE_QUERY_PANE_H */
