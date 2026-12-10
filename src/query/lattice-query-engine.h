/* lattice-query-engine.h - searching history with LQL
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_QUERY_ENGINE_H
#define LATTICE_QUERY_ENGINE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "query/lattice-query-result.h"
#include "core/lattice-app.h"

G_BEGIN_DECLS

/**
 * LATTICE_QUERY_QUICK_LIMIT:
 *
 * How many messages a quick search lists.
 */
#define LATTICE_QUERY_QUICK_LIMIT (200)

/**
 * LATTICE_QUERY_HISTORY_MAX:
 *
 * How many past queries the engine remembers.
 */
#define LATTICE_QUERY_HISTORY_MAX (100)

/* ── LatticeQueryCompletion ──────────────────────────────────────────── */

#define LATTICE_TYPE_QUERY_COMPLETION (lattice_query_completion_get_type ())

/**
 * LatticeQueryCompletion:
 *
 * One completion candidate while typing a query: what to show, a detail
 * line, and the text that replaces a byte range of the query.
 */
typedef struct _LatticeQueryCompletion LatticeQueryCompletion;

GType
lattice_query_completion_get_type(void) G_GNUC_CONST;

LatticeQueryCompletion *
lattice_query_completion_ref(
	LatticeQueryCompletion *self
);

void
lattice_query_completion_unref(
	LatticeQueryCompletion *self
);

const gchar *
lattice_query_completion_get_label(
	LatticeQueryCompletion *self
);

const gchar *
lattice_query_completion_get_detail(
	LatticeQueryCompletion *self
);

const gchar *
lattice_query_completion_get_insert_text(
	LatticeQueryCompletion *self
);

guint
lattice_query_completion_get_offset(
	LatticeQueryCompletion *self
);

guint
lattice_query_completion_get_length(
	LatticeQueryCompletion *self
);

gchar *
lattice_query_completion_apply(
	LatticeQueryCompletion *self,
	const gchar            *text,
	guint                  *cursor
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeQueryCompletion, lattice_query_completion_unref)

/* ── LatticeQuerySpan ────────────────────────────────────────────────── */

#define LATTICE_TYPE_QUERY_SPAN (lattice_query_span_get_type ())

/**
 * LatticeQuerySpan:
 * @offset: byte offset in the query text
 * @length: byte length
 * @kind: what the text is: "command", "source", "function", "keyword",
 *   "constant", "type", "field", "parameter-name", "parameter", "string",
 *   "number", "duration", "operator", "pipe", "punctuation", "comment"
 *   or "error"
 *
 * One highlighted stretch of a query.
 */
typedef struct _LatticeQuerySpan LatticeQuerySpan;

struct _LatticeQuerySpan
{
	guint        offset;
	guint        length;
	const gchar *kind;
};

GType
lattice_query_span_get_type(void) G_GNUC_CONST;

LatticeQuerySpan *
lattice_query_span_copy(
	const LatticeQuerySpan *self
);

void
lattice_query_span_free(
	LatticeQuerySpan *self
);

/* ── LatticeQueryEngine ──────────────────────────────────────────────── */

#define LATTICE_TYPE_QUERY_ENGINE (lattice_query_engine_get_type ())

G_DECLARE_FINAL_TYPE(LatticeQueryEngine, lattice_query_engine, LATTICE, QUERY_ENGINE, GObject)

LatticeQueryEngine *
lattice_app_get_query_engine(
	LatticeApp *self
);

LatticeQueryEngine *
lattice_query_engine_new(
	LatticeApp *app
);

void
lattice_query_engine_set_now(
	LatticeQueryEngine *self,
	gint64              now_usec
);

void
lattice_query_engine_run_async(
	LatticeQueryEngine  *self,
	const gchar         *query,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_query_engine_run_in_room_async(
	LatticeQueryEngine  *self,
	const gchar         *query,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeQueryResult *
lattice_query_engine_run_in_room_finish(
	LatticeQueryEngine *self,
	GAsyncResult       *result,
	GError            **error
);

LatticeQueryResult *
lattice_query_engine_run_finish(
	LatticeQueryEngine *self,
	GAsyncResult       *result,
	GError            **error
);

LatticeQueryResult *
lattice_query_engine_run_sync(
	LatticeQueryEngine *self,
	const gchar        *query,
	GCancellable       *cancellable,
	GError            **error
);

gboolean
lattice_query_engine_check(
	LatticeQueryEngine *self,
	const gchar        *query,
	GError            **error
);

GPtrArray *
lattice_query_engine_complete(
	LatticeQueryEngine *self,
	const gchar        *query,
	guint               cursor
);

GPtrArray *
lattice_query_engine_highlight(
	LatticeQueryEngine *self,
	const gchar        *query
);

gchar *
lattice_query_engine_describe(
	LatticeQueryEngine *self
);

GStrv
lattice_query_engine_get_history(
	LatticeQueryEngine *self
);

void
lattice_query_engine_add_history(
	LatticeQueryEngine *self,
	const gchar        *query
);

void
lattice_query_engine_set_history_file(
	LatticeQueryEngine *self,
	const gchar        *path
);

GPtrArray *
lattice_query_engine_get_saved(
	LatticeQueryEngine *self
);

gboolean
lattice_query_engine_save(
	LatticeQueryEngine *self,
	const gchar        *name,
	const gchar        *query,
	GError            **error
);

void
lattice_app_reveal_event_async(
	LatticeApp          *self,
	const gchar         *room_id,
	const gchar         *event_id,
	gint64               ts_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint
lattice_app_reveal_event_finish(
	LatticeApp   *self,
	GAsyncResult *result,
	GError      **error
);

void
lattice_app_index_room_async(
	LatticeApp          *self,
	const gchar         *room_id,
	guint                backfill_days,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gint64
lattice_app_index_room_finish(
	LatticeApp   *self,
	GAsyncResult *result,
	GError      **error
);

gboolean
lattice_query_is_lql(
	const gchar *text
);

gchar *
lattice_query_quick_to_lql(
	const gchar *text,
	const gchar *room_id,
	GError     **error
);

G_END_DECLS

#endif /* LATTICE_QUERY_ENGINE_H */
