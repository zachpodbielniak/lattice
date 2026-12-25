/* lattice-bridge-threads-private.h - one room's threads, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice: the matrix-glib bridge keeps one of these per
 * room (lattice-bridge-threads.c).  It turns the room's MatrixThreads
 * into LatticeThreads (the thread list and the summaries under root
 * messages) and builds a thread view (a LatticeTimelineModel of the
 * root and its replies) when a frontend asks for one.
 */

#ifndef LATTICE_BRIDGE_THREADS_PRIVATE_H
#define LATTICE_BRIDGE_THREADS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-bridge-threads-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"
#include "bridge/lattice-matrix-bridge-private.h"

G_BEGIN_DECLS

/* Replies fetched per thread pagination request. */
#define LATTICE_BRIDGE_THREAD_PAGE_SIZE (30)

/* Threads asked of the server per refresh (/threads). */
#define LATTICE_BRIDGE_THREAD_LIST_LIMIT (50)

typedef struct _LatticeBridgeThreads LatticeBridgeThreads;

G_GNUC_INTERNAL LatticeBridgeThreads *
lattice_bridge_threads_new(
	LatticeMatrixBridge *bridge,
	MatrixRoom          *room
);

G_GNUC_INTERNAL void
lattice_bridge_threads_free(
	LatticeBridgeThreads *self
);

G_GNUC_INTERNAL const gchar *
lattice_bridge_thread_root_of(
	MatrixEvent *event
);

G_GNUC_INTERNAL GListModel *
lattice_bridge_threads_get_list(
	LatticeBridgeThreads *self
);

G_GNUC_INTERNAL LatticeThread *
lattice_bridge_threads_lookup(
	LatticeBridgeThreads *self,
	const gchar          *root_id
);

G_GNUC_INTERNAL void
lattice_bridge_threads_attach_main(
	LatticeBridgeThreads *self,
	LatticeTimelineModel *main_timeline
);

G_GNUC_INTERNAL LatticeTimelineModel *
lattice_bridge_threads_get_timeline(
	LatticeBridgeThreads *self,
	const gchar          *root_id
);

G_GNUC_INTERNAL void
lattice_bridge_threads_feed(
	LatticeBridgeThreads *self,
	MatrixEvent          *event
);

G_GNUC_INTERNAL void
lattice_bridge_threads_apply_echo(
	LatticeBridgeThreads *self,
	MatrixEvent          *echo,
	const gchar          *txn
);

G_GNUC_INTERNAL void
lattice_bridge_threads_update_counts(
	LatticeBridgeThreads *self
);

G_GNUC_INTERNAL void
lattice_bridge_threads_refresh(
	LatticeBridgeThreads *self
);

G_GNUC_INTERNAL gboolean
lattice_bridge_threads_can_paginate(
	LatticeBridgeThreads *self,
	const gchar          *root_id
);

/* @task (nullable, taken) returns TRUE when the page is there, or there is
 * none to load; an error when the server refused it. */
G_GNUC_INTERNAL void
lattice_bridge_threads_paginate(
	LatticeBridgeThreads *self,
	const gchar          *root_id,
	GTask                *task
);

G_GNUC_INTERNAL void
lattice_bridge_threads_mark_read(
	LatticeBridgeThreads *self,
	const gchar          *root_id,
	gboolean              public_receipt
);

/* Implemented in lattice-matrix-bridge.c, for the threads code. */

G_GNUC_INTERNAL const gchar *
lattice_matrix_bridge_txn_for_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *event
);

G_GNUC_INTERNAL const gchar *
lattice_matrix_bridge_own_user_id_internal(
	LatticeMatrixBridge *self
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_config_bool_internal(
	LatticeMatrixBridge *self,
	const gchar         *key
);

G_GNUC_INTERNAL LatticeBridgeThreads *
lattice_matrix_bridge_get_threads_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_END_DECLS

#endif /* LATTICE_BRIDGE_THREADS_PRIVATE_H */
