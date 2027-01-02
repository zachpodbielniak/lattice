/* lattice-daemon-private.h - what the daemon's files share
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DAEMON_PRIVATE_H
#define LATTICE_DAEMON_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-daemon-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "ipc/lattice-ipc-private.h"

G_BEGIN_DECLS

typedef struct _LatticeHost LatticeHost;

/* One connected client. */
typedef struct
{
	LatticeDaemon  *daemon;      /* borrowed */
	LatticeIpcLink *link;
	gchar          *name;        /* "gtk4", "tui", "cmacs", ... */
	gboolean        greeted;     /* it was told what there is: every event from now on */
	gboolean        settled;     /* and what waited for it (on_greeted()) */
	gboolean        window;      /* it can show itself (window.show) */
	gboolean        library;     /* it has liblattice: it runs what lattice-daemon-host.c does itself */
	gboolean        locked;      /* its app lock is closed */
	gboolean        active;      /* the user is at it */
	gboolean        told;        /* it said so itself (client.state): @locked is known */
	gchar          *focus;       /* "account\nroom" on its screen, or NULL */
	GHashTable     *media;       /* handle -> GBytes, being read */
	guint           next_media;
	GHashTable     *attempts;    /* id -> its QR sign-ins (lattice-daemon-qr.c) */
	GHashTable     *reaches;     /* id -> its searches (lattice-daemon-search.c) */
	LatticeHost    *host;        /* what it has us run for it (lattice-daemon-host.c) */
} LatticePeer;

typedef struct _LatticeWatch LatticeWatch;
typedef struct _LatticeSecurityWatch LatticeSecurityWatch;
typedef struct _LatticeCallsWatch LatticeCallsWatch;

/* ── lattice-daemon.c ────────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeApp *
lattice_daemon_get_app_internal(
	LatticeDaemon *self
);

/* The watch of the account @params names, or NULL with @error set. */
G_GNUC_INTERNAL LatticeWatch *
lattice_daemon_find_watch_internal(
	LatticeDaemon  *self,
	JsonObject     *params,
	GError        **error
);

/* Tells every greeted client; takes @params. */
G_GNUC_INTERNAL void
lattice_daemon_broadcast_internal(
	LatticeDaemon *self,
	const gchar   *event,
	JsonObject    *params
);

/* Names the sessions @controller's room asks about, to clients (transfer
 * full); NULL when nothing asks. */
G_GNUC_INTERNAL gchar *
lattice_daemon_unverified_key_internal(
	LatticeChatController *controller
);

/* The rooms of @watch's account, to every greeted client. */
G_GNUC_INTERNAL void
lattice_daemon_send_rooms_internal(
	LatticeDaemon *self,
	LatticeWatch  *watch
);

/* Whether a client other than @but's looks at @widget. */
G_GNUC_INTERNAL gboolean
lattice_daemon_is_shown_internal(
	LatticeDaemon         *self,
	LatticeHost           *but,
	LatticeWidgetInstance *widget
);

/* What a client changed about itself: locks, focus, activity. */
G_GNUC_INTERNAL void
lattice_daemon_peer_changed_internal(
	LatticeDaemon *self,
	LatticePeer   *peer
);

/* Greets @peer: the accounts go out, then their rooms. */
G_GNUC_INTERNAL JsonObject *
lattice_daemon_greet_internal(
	LatticeDaemon *self,
	LatticePeer   *peer
);

G_GNUC_INTERNAL JsonObject *
lattice_daemon_describe_internal(
	LatticeDaemon *self
);

/* ::stop-requested; @restart: start again afterwards. */
G_GNUC_INTERNAL void
lattice_daemon_request_stop_internal(
	LatticeDaemon *self,
	gboolean       restart
);

/* ── lattice-daemon-watch.c: an account, mirrored to the clients ─────── */

G_GNUC_INTERNAL LatticeWatch *
lattice_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account
);

G_GNUC_INTERNAL void
lattice_watch_free(
	LatticeWatch *self
);

G_GNUC_INTERNAL LatticeAccount *
lattice_watch_get_account(
	LatticeWatch *self
);

G_GNUC_INTERNAL JsonObject *
lattice_watch_describe(
	LatticeWatch *self
);

G_GNUC_INTERNAL JsonObject *
lattice_account_describe_state_internal(
	LatticeAccount *a
);

/* Every room, to one client; before the store was read only those that are
 * there, without saying that there are no others. */
G_GNUC_INTERNAL void
lattice_watch_send_rooms(
	LatticeWatch *self,
	LatticePeer  *peer
);

/* Forgets a client that went. */
G_GNUC_INTERNAL void
lattice_watch_drop_peer(
	LatticeWatch *self,
	LatticePeer  *peer
);

/* The controller messages of @room_id (in thread @root_id) go through. */
G_GNUC_INTERNAL LatticeChatController *
lattice_watch_get_controller(
	LatticeWatch  *self,
	const gchar   *room_id,
	const gchar   *root_id,
	GError       **error
);

/* From now on @peer hears of the room's (thread's) timeline, members,
 * details or threads; what there is goes out first. */
G_GNUC_INTERNAL gboolean
lattice_watch_open_timeline(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	const gchar   *root_id,
	GError       **error
);

G_GNUC_INTERNAL gboolean
lattice_watch_open_members(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
);

G_GNUC_INTERNAL JsonObject *
lattice_watch_open_room(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
);

G_GNUC_INTERNAL gboolean
lattice_watch_open_threads(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
);

/* The packs a room can use ("" or NULL: the account's own), now and from
 * now on (emotes.changed). */
G_GNUC_INTERNAL JsonObject *
lattice_watch_open_emotes(
	LatticeWatch *self,
	const gchar  *room_id
);

/* The account changed in a way no signal tells of. */
G_GNUC_INTERNAL void
lattice_watch_touch(
	LatticeWatch *self
);

/* The room's running live locations (room.live). */
G_GNUC_INTERNAL gboolean
lattice_watch_open_live(
	LatticeWatch  *self,
	LatticePeer   *peer,
	const gchar   *room_id,
	GError       **error
);

/* Sends what is waiting now, not in a moment. */
G_GNUC_INTERNAL void
lattice_watch_flush(
	LatticeWatch *self
);

/* The encryption settings of the account (lattice-daemon-security.c). */
G_GNUC_INTERNAL LatticeSecurityWatch *
lattice_watch_get_security(
	LatticeWatch *self
);

/* ── lattice-daemon-security.c ───────────────────────────────────────── */

/* @on_notify (with @user_data) hears of every change of the state. */
G_GNUC_INTERNAL LatticeSecurityWatch *
lattice_security_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account,
	GCallback       on_notify,
	gpointer        user_data
);

G_GNUC_INTERNAL void
lattice_security_watch_free(
	LatticeSecurityWatch *self,
	gpointer              user_data
);

G_GNUC_INTERNAL JsonObject *
lattice_security_describe_internal(
	LatticeSecurityCenter *center
);

G_GNUC_INTERNAL JsonArray *
lattice_security_watch_describe_sessions(
	LatticeSecurityWatch *self
);

/* Runs @call, "security." taken off its method; FALSE: no such method. */
G_GNUC_INTERNAL gboolean
lattice_security_watch_run(
	LatticeSecurityWatch *self,
	const gchar          *method,
	LatticeIpcCall       *call,
	JsonObject           *params
);

/* ── lattice-daemon-methods.c ────────────────────────────────────────── */

/* Runs @call; FALSE when there is no such method. */
G_GNUC_INTERNAL gboolean
lattice_daemon_methods_run(
	LatticePeer    *peer,
	LatticeIpcCall *call
);

/* ── lattice-daemon-account.c: what an account's settings pages do ───── */

/* Runs @call; FALSE when there is no such method. */
G_GNUC_INTERNAL gboolean
lattice_daemon_account_run(
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
);

/* room.action's rarer half: moderation, upgrades, spaces. */
G_GNUC_INTERNAL gboolean
lattice_daemon_account_run_room(
	LatticeRoom    *room,
	const gchar    *action,
	LatticeIpcCall *call,
	JsonObject     *params
);

/* ── lattice-daemon-qr.c ─────────────────────────────────────────────── */

G_GNUC_INTERNAL void
lattice_daemon_qr_free(
	gpointer data
);

G_GNUC_INTERNAL void
lattice_daemon_qr_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
);

/* ── lattice-daemon-calls.c ──────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeCallsWatch *
lattice_watch_get_calls(
	LatticeWatch *self
);

G_GNUC_INTERNAL LatticeCallsWatch *
lattice_calls_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account
);

G_GNUC_INTERNAL void
lattice_calls_watch_free(
	LatticeCallsWatch *self
);

G_GNUC_INTERNAL void
lattice_calls_watch_reset(
	LatticeCallsWatch *self
);

G_GNUC_INTERNAL void
lattice_calls_watch_drop_peer(
	LatticeCallsWatch *self,
	LatticePeer       *peer
);

/* Runs @asked, a call.* method; FALSE: no such method. */
G_GNUC_INTERNAL gboolean
lattice_calls_watch_run(
	LatticeCallsWatch *self,
	LatticePeer       *peer,
	LatticeIpcCall    *asked,
	JsonObject        *params
);

/* ── lattice-daemon-search.c ─────────────────────────────────────────── */

G_GNUC_INTERNAL void
lattice_daemon_reach_free(
	gpointer data
);

G_GNUC_INTERNAL void
lattice_daemon_search_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
);

/* ── lattice-daemon-host.c: for clients without the library ──────────── */

G_GNUC_INTERNAL LatticeHost *
lattice_daemon_host_new(
	LatticePeer *peer
);

G_GNUC_INTERNAL void
lattice_daemon_host_free(
	LatticeHost *self
);

/* Whether its client follows the plugins (plugins.open) and may be told. */
G_GNUC_INTERNAL gboolean
lattice_daemon_host_follows_plugins(
	LatticeHost *self
);

/* Whether its client looks at @widget. */
G_GNUC_INTERNAL gboolean
lattice_daemon_host_shows(
	LatticeHost           *self,
	LatticeWidgetInstance *widget
);

G_GNUC_INTERNAL void
lattice_daemon_host_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
);

/* ── lattice-daemon-desktop.c: notifications and the passphrase ──────── */

#define LATTICE_TYPE_DAEMON_NOTIFIER (lattice_daemon_notifier_get_type ())
G_DECLARE_FINAL_TYPE(LatticeDaemonNotifier, lattice_daemon_notifier, LATTICE, DAEMON_NOTIFIER, GObject)

typedef gboolean (*LatticeDaemonShowsRoom)(const gchar *account_id, const gchar *room_id, gpointer user_data);
typedef void     (*LatticeDaemonOpenRoom)(const gchar *account_id, const gchar *room_id, const gchar *token,
                                          gpointer user_data);

G_GNUC_INTERNAL LatticeDaemonNotifier *
lattice_daemon_notifier_new(
	GDBusConnection        *bus,
	LatticeDaemonShowsRoom  shows,
	LatticeDaemonOpenRoom   open,
	gpointer                user_data
);

/* Whether a client tells of the smart folders' watches itself: said once. */
G_GNUC_INTERNAL void
lattice_daemon_notifier_set_watched(
	LatticeDaemonNotifier *self,
	gboolean               watched
);

/* The owner goes: no callback is called any more. */
G_GNUC_INTERNAL void
lattice_daemon_notifier_detach(
	LatticeDaemonNotifier *self
);

G_END_DECLS

#endif /* LATTICE_DAEMON_PRIVATE_H */
