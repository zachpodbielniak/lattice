/* lattice-matrix-bridge-private.h - one account's matrix-glib state as lattice models
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MATRIX_BRIDGE_PRIVATE_H
#define LATTICE_MATRIX_BRIDGE_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-matrix-bridge-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* Events fetched per back-pagination request. */
#define LATTICE_BRIDGE_PAGE_SIZE (30)

/* How long a typing notification lasts on the server, and when lattice
 * sends "stopped typing" after the last keystroke. */
#define LATTICE_BRIDGE_TYPING_TIMEOUT_MS (30000)
#define LATTICE_BRIDGE_TYPING_IDLE_S     (5)
#define LATTICE_BRIDGE_TYPING_RESEND_US  (20 * G_USEC_PER_SEC)

/* The most notifications one room raises per sync batch. */
#define LATTICE_BRIDGE_MAX_NOTIFY_PER_BATCH (10)

/* How long a live encrypted message may wait for its room key before it
 * is judged as the server sees it (still encrypted): push rules must see
 * the plaintext (keywords, mentions, room levels), and keys normally
 * arrive in the same batch or shortly after. */
#define LATTICE_BRIDGE_DECRYPT_WAIT_MS (2000)

/* The most events one room keeps waiting for a key, and remembers as
 * already notified (no event notifies twice). */
#define LATTICE_BRIDGE_MAX_AWAITING  (100)
#define LATTICE_BRIDGE_MAX_NOTIFIED  (512)

#define LATTICE_TYPE_MATRIX_BRIDGE (lattice_matrix_bridge_get_type ())

G_DECLARE_FINAL_TYPE(LatticeMatrixBridge, lattice_matrix_bridge, LATTICE, MATRIX_BRIDGE, GObject)

G_GNUC_INTERNAL LatticeMatrixBridge *
lattice_matrix_bridge_new(
	LatticeAccount *account,
	MatrixClient   *client
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_shutdown(
	LatticeMatrixBridge *self
);

G_GNUC_INTERNAL LatticeRoomListModel *
lattice_matrix_bridge_get_rooms(
	LatticeMatrixBridge *self
);

/* The timeline of a room when it is built already, else NULL. */
G_GNUC_INTERNAL LatticeTimelineModel *
lattice_matrix_bridge_peek_timeline(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL LatticeTimelineModel *
lattice_matrix_bridge_get_timeline(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL GListModel *
lattice_matrix_bridge_get_members(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL LatticeRoom *
lattice_matrix_bridge_get_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_has_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL gchar *
lattice_matrix_bridge_get_typing_label(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_attach_controller(
	LatticeMatrixBridge   *self,
	LatticeChatController *controller
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_open_room(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_mark_read(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_set_room_tag(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *tag,
	gboolean             add
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_set_collapsed_groups(
	LatticeMatrixBridge *self,
	const gchar * const *collapsed
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_set_group_order(
	LatticeMatrixBridge *self,
	const gchar * const *order
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_set_typing(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	gboolean             typing
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_retry_decryption(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id
);

gboolean
lattice_matrix_bridge_set_status(
	LatticeMatrixBridge *self,
	const gchar         *status,
	GError             **error
);

const gchar *
lattice_matrix_bridge_get_status(
	LatticeMatrixBridge *self
);

guint
lattice_matrix_bridge_poll_presence_internal(
	LatticeMatrixBridge *self
);

void
lattice_matrix_bridge_flush_internal(
	LatticeMatrixBridge *self
);

void
lattice_matrix_bridge_set_user_active(
	LatticeMatrixBridge *self,
	gboolean             active
);

GListModel *
lattice_matrix_bridge_get_scheduled(
	LatticeMatrixBridge *self
);

gboolean
lattice_matrix_bridge_send_scheduled_now(
	LatticeMatrixBridge *self,
	const gchar         *id,
	GError             **error
);

gchar *
lattice_matrix_bridge_cancel_scheduled(
	LatticeMatrixBridge *self,
	const gchar         *id,
	GError             **error
);

gboolean
lattice_matrix_bridge_send_held(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	GError             **error
);

gboolean
lattice_matrix_bridge_discard_held(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	GError             **error
);

GPtrArray *
lattice_matrix_bridge_get_held_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

LatticeHeldState
lattice_matrix_bridge_held_state_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *echo
);

void
lattice_matrix_bridge_update_held_internal(
	LatticeMatrixBridge *self
);

void
lattice_matrix_bridge_register_media_internal(
	LatticeMatrixBridge *self,
	MatrixEvent         *event
);

gboolean
lattice_matrix_bridge_is_cleartext_internal(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id
);

gboolean
lattice_matrix_bridge_can_paginate(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

/* The same, whether or not a page is on its way. */
G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_has_older(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_get_timeline_holed(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_paginate_async(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_paginate_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
);

G_GNUC_INTERNAL gboolean
lattice_matrix_bridge_send_text(
	LatticeMatrixBridge  *self,
	const gchar          *room_id,
	const gchar          *text,
	GError              **error
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_download_async(
	LatticeMatrixBridge *self,
	const gchar         *mxc_uri,
	guint                width,
	guint                height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL GBytes *
lattice_matrix_bridge_download_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_fetch_event_async(
	LatticeMatrixBridge *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL LatticeEventData *
lattice_matrix_bridge_fetch_event_finish(
	LatticeMatrixBridge  *self,
	GAsyncResult         *result,
	GError              **error
);

G_GNUC_INTERNAL GListModel *
lattice_matrix_bridge_get_live_locations(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL LatticeCall *
lattice_matrix_bridge_get_call(
	LatticeMatrixBridge *self,
	const gchar         *room_id
);

G_GNUC_INTERNAL gchar *
lattice_matrix_bridge_describe_send_error(
	const GError *error
);

G_GNUC_INTERNAL const gchar *
lattice_matrix_bridge_lookup_upload(
	LatticeMatrixBridge *self,
	const gchar         *sha256
);

G_GNUC_INTERNAL void
lattice_matrix_bridge_remember_upload(
	LatticeMatrixBridge *self,
	const gchar         *sha256,
	const gchar         *mxc
);

G_END_DECLS

#endif /* LATTICE_MATRIX_BRIDGE_PRIVATE_H */
