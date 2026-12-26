/* lattice-bridge-scheduled-private.h - send later, for one account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_BRIDGE_SCHEDULED_PRIVATE_H
#define LATTICE_BRIDGE_SCHEDULED_PRIVATE_H

#include "lattice.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "bridge/lattice-bridge-threads-private.h"
#include <matrix-glib.h>

G_BEGIN_DECLS

typedef struct _LatticeBridgeScheduled LatticeBridgeScheduled;

G_GNUC_INTERNAL LatticeBridgeScheduled *
lattice_bridge_scheduled_new(
	LatticeMatrixBridge *bridge,
	MatrixClient        *client,
	LatticeConfig       *config
);

G_GNUC_INTERNAL void
lattice_bridge_scheduled_free(
	LatticeBridgeScheduled *self
);

G_GNUC_INTERNAL void
lattice_bridge_scheduled_flush(
	LatticeBridgeScheduled *self
);

G_GNUC_INTERNAL GListModel *
lattice_bridge_scheduled_get_model(
	LatticeBridgeScheduled *self
);

G_GNUC_INTERNAL gboolean
lattice_bridge_scheduled_add(
	LatticeBridgeScheduled *self,
	const gchar            *room_id,
	LatticeEventData       *data,
	gint64                  send_at,
	GError                **error
);

G_GNUC_INTERNAL gboolean
lattice_bridge_scheduled_send_now(
	LatticeBridgeScheduled *self,
	const gchar            *id,
	GError                **error
);

G_GNUC_INTERNAL gchar *
lattice_bridge_scheduled_cancel(
	LatticeBridgeScheduled *self,
	const gchar            *id,
	GError                **error
);

/* what the bridge offers the scheduler (lattice-matrix-bridge.c) */

G_GNUC_INTERNAL JsonObject *
lattice_matrix_bridge_scheduled_content_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	LatticeEventData    *data
);

G_GNUC_INTERNAL /* Whether @room_id is encrypted and what a message there needs is not here
 * yet but on its way (not failed): encryption running, and the list of
 * members for the unverified-session gate.  What goes there waits. */
gboolean
lattice_matrix_bridge_not_ready_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

/* Tells the user: "@what: @why". */
void
lattice_matrix_bridge_report_internal(
	LatticeMatrixBridge *self,
	const gchar         *what,
	const gchar         *why
);

gboolean
lattice_matrix_bridge_send_scheduled_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	LatticeEventData    *data,
	GError             **error
);

G_END_DECLS

#endif /* LATTICE_BRIDGE_SCHEDULED_PRIVATE_H */
