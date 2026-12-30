/* lattice-remote-private.h - an account the daemon has, in a client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_REMOTE_PRIVATE_H
#define LATTICE_REMOTE_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-remote-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "ipc/lattice-ipc-private.h"

G_BEGIN_DECLS

typedef struct _LatticeRemoteAccount LatticeRemoteAccount;

/* ── lattice-daemon-client.c ─────────────────────────────────────────── */

/* A request for @account (NULL: for none); takes @params. */
G_GNUC_INTERNAL void
lattice_daemon_client_request_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	const gchar         *method,
	JsonObject          *params,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* The source of @result is the link; never NULL without @error set. */
G_GNUC_INTERNAL JsonObject *
lattice_daemon_client_finish_internal(
	GAsyncResult  *result,
	GError       **error
);

/* lattice_account_manager_load_async() of a client. */
G_GNUC_INTERNAL void
lattice_daemon_client_load_async_internal(
	LatticeDaemonClient *self,
	GTask               *task
);

G_GNUC_INTERNAL void
lattice_daemon_client_set_locked_internal(
	LatticeDaemonClient *self,
	gboolean             locked
);

G_GNUC_INTERNAL void
lattice_daemon_client_set_focus_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	const gchar         *room_id
);

G_GNUC_INTERNAL void
lattice_daemon_client_set_active_internal(
	LatticeDaemonClient *self,
	gboolean             active
);

/* Signing in: @how is password, sso or oidc; completes @task (taken). */
G_GNUC_INTERNAL void
lattice_daemon_client_login_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	GTask               *task,
	const gchar         *how,
	const gchar         *user,
	const gchar         *password,
	const gchar         *idp
);

/* ── lattice-remote.c ────────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeRemoteAccount *
lattice_remote_account_new(
	LatticeDaemonClient *client,
	LatticeAccount      *account
);

/* Another object stands for the account now. */
G_GNUC_INTERNAL void
lattice_remote_account_set_account(
	LatticeRemoteAccount *self,
	LatticeAccount       *account
);

G_GNUC_INTERNAL void
lattice_remote_account_free(
	LatticeRemoteAccount *self
);

/* An event of the daemon about this account. */
G_GNUC_INTERNAL void
lattice_remote_account_event(
	LatticeRemoteAccount *self,
	const gchar          *event,
	JsonObject           *params
);

/* Connected again (or the daemon's models are new): what was open is asked
 * for again. */
G_GNUC_INTERNAL void
lattice_remote_account_reopen(
	LatticeRemoteAccount *self
);

G_GNUC_INTERNAL LatticeRoomListModel *
lattice_remote_account_get_rooms(
	LatticeRemoteAccount *self
);

/* The timeline of a room when this client has it, else NULL: opens nothing. */
G_GNUC_INTERNAL LatticeTimelineModel *
lattice_remote_account_peek_timeline(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

G_GNUC_INTERNAL LatticeTimelineModel *
lattice_remote_account_get_timeline(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
);

G_GNUC_INTERNAL GListModel *
lattice_remote_account_get_members(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

G_GNUC_INTERNAL LatticeRoom *
lattice_remote_account_get_room(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

G_GNUC_INTERNAL GListModel *
lattice_remote_account_get_threads(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

G_GNUC_INTERNAL LatticeThread *
lattice_remote_account_get_thread(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
);

G_GNUC_INTERNAL gchar *
lattice_remote_account_get_typing_label(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

G_GNUC_INTERNAL void
lattice_remote_account_attach_controller(
	LatticeRemoteAccount  *self,
	LatticeChatController *controller
);

G_GNUC_INTERNAL gboolean
lattice_remote_account_can_load_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id
);

/* Whether the room has older messages, also while some are on their way. */
G_GNUC_INTERNAL gboolean
lattice_remote_account_has_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

/* The room's running live locations; fills when the daemon answers. */
G_GNUC_INTERNAL GListModel *
lattice_remote_account_get_live(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

/* The room's call, as the daemon has it. */
G_GNUC_INTERNAL LatticeCall *
lattice_remote_account_get_call(
	LatticeRemoteAccount *self,
	const gchar          *room_id
);

/* A picture of a call arrived (call.frame). */
G_GNUC_INTERNAL void
lattice_remote_account_take_frame(
	LatticeRemoteAccount *self,
	JsonObject           *params
);

/* The connection is gone. */
G_GNUC_INTERNAL void
lattice_remote_account_lost(
	LatticeRemoteAccount *self
);

/* The daemon works out how far back a search of @reach's room goes; it
 * hears lattice_search_reach_remote_event_internal() until it closes. */
G_GNUC_INTERNAL void
lattice_remote_account_open_reach(
	LatticeRemoteAccount *self,
	LatticeSearchReach   *reach
);

G_GNUC_INTERNAL void
lattice_remote_account_close_reach(
	LatticeRemoteAccount *self,
	LatticeSearchReach   *reach
);

/* ── lattice-search-reach.c ── */

G_GNUC_INTERNAL const gchar *
lattice_search_reach_get_id_internal(
	LatticeSearchReach *self
);

/* @event is "changed" or "fetched". */
G_GNUC_INTERNAL void
lattice_search_reach_remote_event_internal(
	LatticeSearchReach *self,
	const gchar        *event,
	JsonObject         *params
);

G_GNUC_INTERNAL JsonObject *
lattice_search_reach_to_json_internal(
	LatticeSearchReach *self
);

/* Completes @task (taken) with a boolean; NULL when nobody waits. */
G_GNUC_INTERNAL void
lattice_remote_account_load_older(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *root_id,
	guint                 limit,
	GTask                *task
);

/* Completes @task (taken) with a GBytes. */
G_GNUC_INTERNAL void
lattice_remote_account_download(
	LatticeRemoteAccount *self,
	const gchar          *mxc_uri,
	guint                 width,
	guint                 height,
	GTask                *task
);

/* Completes @task (taken) with a LatticeEventData. */
G_GNUC_INTERNAL void
lattice_remote_account_fetch_event(
	LatticeRemoteAccount *self,
	const gchar          *room_id,
	const gchar          *event_id,
	GTask                *task
);

/* Completes @task (taken) with TRUE or the daemon's error. */
G_GNUC_INTERNAL void
lattice_remote_account_run(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	GTask                *task
);

/* The same with the string @member of the answer. */
G_GNUC_INTERNAL void
lattice_remote_account_run_string(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	const gchar          *member,
	GTask                *task
);

/* The same with the answer itself (a JsonObject). */
G_GNUC_INTERNAL void
lattice_remote_account_run_object(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params,
	GTask                *task
);

/* Nobody waits for the answer; a refusal is the account's action-failed. */
G_GNUC_INTERNAL void
lattice_remote_account_tell(
	LatticeRemoteAccount *self,
	const gchar          *method,
	JsonObject           *params
);

/* Makes the pointer an asynchronous call answers with from the daemon's
 * reply; NULL with @error set.  @task is the call's own. */
typedef gpointer (*LatticeRemoteRead)(GTask *task, JsonObject *reply, GError **error);

/* Lets the daemon do an asynchronous call when it has the account: the
 * result goes to @callback as a #GTask of @source, tagged @tag.  FALSE
 * when this process has the account: go on.
 *
 * After @method come the parameters, NULL-terminated: a name, then its
 * type and value: 's' const gchar * (may be NULL), 'b' gboolean, 'i'
 * gint64, 'v' const gchar * const * (may be NULL).
 *
 * @read makes the result, freed with @destroy; NULL: a boolean.  A @read
 * without a @destroy only looks at the reply: the result is a boolean. */
G_GNUC_INTERNAL gboolean
lattice_remote_ask_internal(
	LatticeAccount      *account,
	gpointer             source,
	gpointer             tag,
	LatticeRemoteRead    read,
	GDestroyNotify       destroy,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data,
	const gchar         *method,
	...
) G_GNUC_NULL_TERMINATED;

/* A LatticeRemoteRead: the member "room" of the reply, as a string. */
G_GNUC_INTERNAL gpointer
lattice_remote_read_room(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
);

/* ── lattice-remote-secrets.c ────────────────────────────────────────── */

/* A MatrixSecretStore for a client's own secrets, kept by the daemon. */
G_GNUC_INTERNAL GObject *
lattice_remote_secrets_new_internal(
	LatticeDaemonClient *client
);

/* ── lattice-account.c ───────────────────────────────────────────────── */

G_GNUC_INTERNAL void
lattice_account_set_remote_internal(
	LatticeAccount      *self,
	LatticeDaemonClient *client
);

G_GNUC_INTERNAL LatticeRemoteAccount *
lattice_account_get_remote_internal(
	LatticeAccount *self
);

/* @self takes over what @from (the same user) has of the daemon. */
G_GNUC_INTERNAL void
lattice_account_take_remote_internal(
	LatticeAccount *self,
	LatticeAccount *from
);

G_GNUC_INTERNAL guint64
lattice_account_get_remote_upload_limit_internal(
	LatticeAccount *self
);

/* The state the daemon described. */
G_GNUC_INTERNAL void
lattice_account_apply_state_internal(
	LatticeAccount *self,
	JsonObject     *state
);

/* The connection is gone: offline, and why. */
G_GNUC_INTERNAL void
lattice_account_set_unreachable_internal(
	LatticeAccount *self,
	const gchar    *why
);

G_GNUC_INTERNAL void
lattice_account_emit_open_uri_internal(
	LatticeAccount *self,
	const gchar    *uri
);

/* Why something that needs the engine cannot be done here: signed out, or
 * a client of the daemon. */
G_GNUC_INTERNAL const gchar *
lattice_account_describe_no_client_internal(
	LatticeAccount *self
);

/* ── lattice-account-manager.c ───────────────────────────────────────── */

G_GNUC_INTERNAL void
lattice_account_manager_set_daemon_client_internal(
	LatticeAccountManager *self,
	LatticeDaemonClient   *client
);

G_GNUC_INTERNAL LatticeDaemonClient *
lattice_account_manager_get_daemon_client_internal(
	LatticeAccountManager *self
);

/* The daemon's accounts, in its order; @active: which one to show when
 * none is shown yet. */
G_GNUC_INTERNAL void
lattice_account_manager_apply_accounts_internal(
	LatticeAccountManager *self,
	JsonArray             *accounts,
	const gchar           *active
);

/* ── lattice-room.c ──────────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeRoom *
lattice_room_new_remote_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	GListModel     *members
);

/* What the daemon said about the room; NULL when this process has it. */
G_GNUC_INTERNAL JsonObject *
lattice_room_get_details_internal(
	LatticeRoom *self
);

/* What the daemon says about the room (room.details). */
G_GNUC_INTERNAL void
lattice_room_set_details_internal(
	LatticeRoom *self,
	JsonObject  *details
);

G_END_DECLS

#endif /* LATTICE_REMOTE_PRIVATE_H */
