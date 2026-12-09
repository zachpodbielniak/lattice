/* lattice-query-private.h - the query layer's internals (liblql inside)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only liblattice sees this header: it names liblql and matrix-glib
 * types, which never appear in a public header (both are linked in
 * privately; make layering-check enforces it).
 */

#ifndef LATTICE_QUERY_PRIVATE_H
#define LATTICE_QUERY_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-query-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include <lql.h>
#include <matrix-glib.h>

G_BEGIN_DECLS

/* ── Results ─────────────────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeQueryResult *
lattice_query_result_new_internal(
	LqlTable    *table,
	const gchar *warning,
	gint64       elapsed_ms
);

G_GNUC_INTERNAL gchar *
lattice_query_format_value_internal(
	const LqlValue *value
);

/* ── Data: what the sources read (lattice-query-data.c) ──────────────── */

/*
 * LatticeQueryRoom:
 * One room as the query sources see it, from whichever account (or the
 * demo) has it.
 */
typedef struct
{
	gchar            *room_id;
	gchar            *name;
	gchar            *account;      /* the account's user id */
	LatticeRoomFlags  flags;
	guint             unread;
	guint             highlights;
	gint64            last_activity; /* ms */
	GStrv             spaces;
} LatticeQueryRoom;

/*
 * LatticeQueryHit:
 * One message row and the account it came from.
 */
typedef struct
{
	MatrixIndexedEvent *event;
	const gchar        *account;   /* owned by the context's room table */
} LatticeQueryHit;

/*
 * LatticeQueryContext:
 * What one query run reads, gathered once: the rooms of every signed-in
 * account (or the demo), and members as they are asked for.
 */
typedef struct _LatticeQueryContext LatticeQueryContext;

G_GNUC_INTERNAL LatticeQueryContext *
lattice_query_context_new_internal(
	LatticeApp *app
);

G_GNUC_INTERNAL void
lattice_query_context_free_internal(
	LatticeQueryContext *self
);

G_GNUC_INTERNAL GPtrArray *
lattice_query_context_get_rooms_internal(
	LatticeQueryContext *self
);

G_GNUC_INTERNAL LatticeQueryRoom *
lattice_query_context_lookup_room_internal(
	LatticeQueryContext *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL GListModel *
lattice_query_context_get_members_internal(
	LatticeQueryContext *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL const gchar *
lattice_query_context_member_name_internal(
	LatticeQueryContext *self,
	const gchar         *room_id,
	const gchar         *user_id
);

G_GNUC_INTERNAL const gchar *
lattice_query_context_get_own_user_id_internal(
	LatticeQueryContext *self
);

G_GNUC_INTERNAL GPtrArray *
lattice_query_context_find_events_internal(
	LatticeQueryContext *self,
	MatrixEventQuery    *query,
	gboolean            *truncated,
	GError             **error
);

G_GNUC_INTERNAL gchar *
lattice_query_resolve_room_internal(
	LatticeQueryContext *self,
	const gchar         *name
);

G_GNUC_INTERNAL gchar *
lattice_query_resolve_user_internal(
	LatticeQueryContext *self,
	const gchar         *name
);

/* ── Sources and functions (lattice-query-sources.c) ─────────────────── */

/*
 * LatticeQueryRun:
 * What one run shares with its sources and functions (reference
 * counted; the sources and functions hold it): the app, the data context
 * (made when first needed: it reads every room), the row cap, and
 * whether a source was cut short.  Each run has an environment of its
 * own, so runs never share state.
 */
typedef struct
{
	LatticeApp          *app;        /* weak: the engine's app outlives its runs */
	LatticeQueryContext *context;    /* NULL until a source or function needs it */
	guint                max_rows;
	gboolean             truncated;
} LatticeQueryRun;

G_GNUC_INTERNAL LatticeQueryRun *
lattice_query_run_new_internal(
	LatticeApp *app,
	guint       max_rows
);

G_GNUC_INTERNAL LatticeQueryRun *
lattice_query_run_ref_internal(
	LatticeQueryRun *run
);

G_GNUC_INTERNAL void
lattice_query_run_unref_internal(
	LatticeQueryRun *run
);

G_GNUC_INTERNAL LatticeQueryContext *
lattice_query_run_get_context_internal(
	LatticeQueryRun *run
);

G_GNUC_INTERNAL void
lattice_query_register_internal(
	LqlEnvironment  *environment,
	LatticeQueryRun *run
);

G_END_DECLS

#endif /* LATTICE_QUERY_PRIVATE_H */
