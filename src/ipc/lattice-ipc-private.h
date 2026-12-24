/* lattice-ipc-private.h - what the daemon and its clients say to each other
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_IPC_PRIVATE_H
#define LATTICE_IPC_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-ipc-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "model/lattice-timeline-journal-private.h"

#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* The protocol's version: a client and a daemon that differ in it do not
 * talk.  Raise it for a change an older side would misread; new methods,
 * events and fields need no new version. */
#define LATTICE_IPC_VERSION (1)

/* The most bytes of one message, either way; a peer that sends more is
 * cut off. */
#define LATTICE_IPC_MAX_MESSAGE (16 * 1024 * 1024)

/* Unsent bytes a slow reader may pile up before it is cut off. */
#define LATTICE_IPC_MAX_BACKLOG (64 * 1024 * 1024)

/* Media crosses in pieces of this many bytes (before base64). */
#define LATTICE_IPC_MEDIA_CHUNK (512 * 1024)

/* ── the socket ──────────────────────────────────────────────────────── */

/* $XDG_RUNTIME_DIR/lattice/<hash of the store>.sock */
G_GNUC_INTERNAL gchar *
lattice_ipc_socket_path(
	const gchar *data_dir
);

/* ── plain data as JSON (lattice-ipc-codec.c) ────────────────────────── */

G_GNUC_INTERNAL JsonObject *
lattice_ipc_event_to_json(
	const LatticeEventData *data
);

G_GNUC_INTERNAL LatticeEventData *
lattice_ipc_event_from_json(
	JsonObject *object
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_room_to_json(
	LatticeRoomListItem *item
);

G_GNUC_INTERNAL LatticeRoomData *
lattice_ipc_room_from_json(
	JsonObject *object
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_member_to_json(
	LatticeMember *member
);

G_GNUC_INTERNAL LatticeMember *
lattice_ipc_member_from_json(
	JsonObject *object
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_thread_to_json(
	LatticeThread *thread
);

/* Fills @thread, or makes one for @room_id when it is NULL. */
G_GNUC_INTERNAL LatticeThread *
lattice_ipc_thread_from_json(
	JsonObject    *object,
	const gchar   *room_id,
	LatticeThread *thread
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_poll_to_json(
	LatticePoll *poll
);

G_GNUC_INTERNAL LatticePoll *
lattice_ipc_poll_from_json(
	JsonObject  *object,
	LatticePoll *poll
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_change_to_json(
	const LatticeTimelineChange *change
);

/* Applies one change to @timeline; @threads and @polls (id -> object) are
 * where the client keeps the objects the rows point at. */
G_GNUC_INTERNAL gboolean
lattice_ipc_change_apply_json(
	JsonObject           *object,
	LatticeTimelineModel *timeline,
	const gchar          *room_id,
	GHashTable           *threads,
	GHashTable           *polls
);

/* Readers that take anything a peer sends: the default for a member that
 * is missing or of another type. */
G_GNUC_INTERNAL const gchar *
lattice_ipc_get_string(
	JsonObject  *object,
	const gchar *name
);

G_GNUC_INTERNAL gint64
lattice_ipc_get_int(
	JsonObject  *object,
	const gchar *name,
	gint64       fallback
);

G_GNUC_INTERNAL gboolean
lattice_ipc_get_bool(
	JsonObject  *object,
	const gchar *name
);

G_GNUC_INTERNAL gdouble
lattice_ipc_get_double(
	JsonObject  *object,
	const gchar *name
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_get_object(
	JsonObject  *object,
	const gchar *name
);

G_GNUC_INTERNAL JsonArray *
lattice_ipc_get_array(
	JsonObject  *object,
	const gchar *name
);

G_GNUC_INTERNAL gchar **
lattice_ipc_get_strv(
	JsonObject  *object,
	const gchar *name
);

/* Nothing is set for NULL. */
G_GNUC_INTERNAL void
lattice_ipc_set_string(
	JsonObject  *object,
	const gchar *name,
	const gchar *value
);

G_GNUC_INTERNAL void
lattice_ipc_set_strv(
	JsonObject          *object,
	const gchar         *name,
	const gchar * const *value
);

/* Enums travel as nicks ("message", "sending"), flags as arrays of them. */
G_GNUC_INTERNAL void
lattice_ipc_set_enum(
	JsonObject  *object,
	const gchar *name,
	GType        type,
	gint         value
);

G_GNUC_INTERNAL gint
lattice_ipc_get_enum(
	JsonObject  *object,
	const gchar *name,
	GType        type,
	gint         fallback
);

/* ── the link (lattice-ipc-link.c) ───────────────────────────────────── */

#define LATTICE_TYPE_IPC_LINK (lattice_ipc_link_get_type ())

G_DECLARE_FINAL_TYPE(LatticeIpcLink, lattice_ipc_link, LATTICE, IPC_LINK, GObject)

/* A request the other side made; answered once. */
typedef struct _LatticeIpcCall LatticeIpcCall;

G_GNUC_INTERNAL LatticeIpcLink *
lattice_ipc_link_new(
	GSocketConnection *connection
);

/* Reads from now on (connect to the signals first). */
G_GNUC_INTERNAL void
lattice_ipc_link_start(
	LatticeIpcLink *self
);

G_GNUC_INTERNAL void
lattice_ipc_link_close(
	LatticeIpcLink *self
);

G_GNUC_INTERNAL gboolean
lattice_ipc_link_get_open(
	LatticeIpcLink *self
);

/* Whether the process at the other end runs as this user. */
G_GNUC_INTERNAL gboolean
lattice_ipc_link_check_peer(
	GSocketConnection  *connection,
	GError            **error
);

/* An event: nobody answers it.  Takes @params (NULL for none). */
G_GNUC_INTERNAL void
lattice_ipc_link_notify(
	LatticeIpcLink *self,
	const gchar    *method,
	JsonObject     *params
);

/* Takes @params (NULL for none). */
G_GNUC_INTERNAL void
lattice_ipc_link_request_async(
	LatticeIpcLink      *self,
	const gchar         *method,
	JsonObject          *params,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* The result (an empty object when there was none), or an error the other
 * side gave: a LATTICE_ERROR keeps its code. */
G_GNUC_INTERNAL JsonObject *
lattice_ipc_link_request_finish(
	LatticeIpcLink  *self,
	GAsyncResult    *result,
	GError         **error
);

G_GNUC_INTERNAL const gchar *
lattice_ipc_call_get_method(
	LatticeIpcCall *call
);

G_GNUC_INTERNAL JsonObject *
lattice_ipc_call_get_params(
	LatticeIpcCall *call
);

/* Cancelled when the link closes or the other side gives up. */
G_GNUC_INTERNAL GCancellable *
lattice_ipc_call_get_cancellable(
	LatticeIpcCall *call
);

/* @before runs before every answer goes out, so that what an answer is
 * about has been told already. */
G_GNUC_INTERNAL void
lattice_ipc_link_set_before_answer(
	LatticeIpcLink *self,
	void          (*before)(gpointer user_data),
	gpointer        user_data
);

/* Whether @cancellable is that of a call of the other side under way here. */
G_GNUC_INTERNAL gboolean
lattice_ipc_link_is_serving(
	LatticeIpcLink *self,
	GCancellable   *cancellable
);

/* Each answers and frees @call; takes @result (NULL for none) or @error. */
G_GNUC_INTERNAL void
lattice_ipc_call_return(
	LatticeIpcCall *call,
	JsonObject     *result
);

G_GNUC_INTERNAL void
lattice_ipc_call_fail(
	LatticeIpcCall *call,
	GError         *error
);

G_END_DECLS

#endif /* LATTICE_IPC_PRIVATE_H */
