/* lattice-daemon.c - one lattice in the background, any number of clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two programs on one account store are two copies of one Matrix device,
 * which breaks its encryption (see lattice-instance.c).  So one process
 * has the store, and everything that wants to show the accounts is a
 * client of it: the window, the terminal, cmacs, a script.
 *
 *   the daemon    the accounts, sync, keys, the send queue, read state,
 *                 notifications, the tray icon
 *   a client      what is on its screen: the open room, the focus, its
 *                 theme, its own app lock
 *
 * The daemon is an ordinary LatticeApp with no frontend.  It listens on a
 * unix socket (lattice_ipc_socket_path()) and speaks JSON-RPC, one message
 * per line; docs/architecture/daemon.org describes the protocol.
 *
 * Who may connect.  The socket hands out decrypted messages, so it is in
 * the user's runtime directory, in a directory only the user can enter,
 * mode 0600, and the other end's user id is checked on every connection.
 * That keeps other users out; a program of the same user could read the
 * keyring anyway.  Access tokens, room keys and the store's key never
 * cross it, and there is no method that would ask for them.  A password
 * (signing in) and the store's passphrase cross it once, from the client
 * the user typed them in, and are wiped.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-daemon-private.h"

#include <errno.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* more clients than this are refused */
#define MAX_PEERS (32)

struct _LatticeDaemon
{
	GObject                parent_instance;

	LatticeApp            *app;
	gchar                 *path;          /* the socket */
	GSocketService        *service;
	gboolean               running;
	gint64                 started;       /* monotonic */
	gchar                 *id;            /* another one at every start */

	GPtrArray             *peers;         /* LatticePeer */
	GPtrArray             *watches;       /* LatticeWatch, one per account */
	gulong                 accounts_id;

	GDBusConnection       *bus;
	LatticeDaemonNotifier *notifier;
	gboolean               loaded;        /* the stored accounts are in (or failed) */
	gchar                 *load_error;
	GPtrArray             *asking;        /* GTask: the passphrase, not given yet */

	/* a room to show in the window that is being started */
	gchar                 *present_account;
	gchar                 *present_room;

	GFileMonitor          *socket_watch;
	GPtrArray             *shows;         /* PluginShow: no client could show them yet */
};

/* the most of them kept, one per plugin */
#define MAX_SHOWS (8)

/* What a plugin that runs here has for the user to read (lattice.show()). */
typedef struct
{
	gchar *id;
	gchar *title;
	gchar *text;
} PluginShow;

static void
plugin_show_free(
	gpointer data
){
	PluginShow *show = data;

	g_free(show->id);
	g_free(show->title);
	g_free(show->text);
	g_free(show);
}

static void lattice_daemon_prompt_iface_init(LatticeSecretPromptInterface *iface);

/* What is asked. */
typedef struct
{
	gchar        *title;
	gchar        *detail;
	gboolean      create;
	GCancellable *answered;   /* cancelled with the first answer: the others stop asking */
	gboolean      one;        /* asked in the client that caused it, only there */
} Question;

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeDaemon, lattice_daemon, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_daemon_prompt_iface_init))

enum
{
	SIGNAL_STOP_REQUESTED,
	SIGNAL_OPEN_WINDOW,
	SIGNAL_CLIENTS_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void ask_peer(LatticeDaemon *self, LatticePeer *peer, GTask *task);

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_daemon_dispose(
	GObject *object
){
	LatticeDaemon *self = LATTICE_DAEMON(object);

	lattice_daemon_shutdown(self);
	g_clear_object(&self->app);
	g_clear_object(&self->bus);
	G_OBJECT_CLASS(lattice_daemon_parent_class)->dispose(object);
}

static void
lattice_daemon_finalize(
	GObject *object
){
	LatticeDaemon *self = LATTICE_DAEMON(object);

	g_ptr_array_unref(self->peers);
	g_ptr_array_unref(self->watches);
	g_ptr_array_unref(self->asking);
	g_ptr_array_unref(self->shows);
	g_free(self->path);
	g_free(self->present_account);
	g_free(self->present_room);
	g_free(self->load_error);
	g_free(self->id);
	G_OBJECT_CLASS(lattice_daemon_parent_class)->finalize(object);
}

static void
lattice_daemon_class_init(
	LatticeDaemonClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_daemon_dispose;
	object_class->finalize = lattice_daemon_finalize;

	/**
	 * LatticeDaemon::stop-requested:
	 * @self: the daemon
	 * @restart: whether it is to start again afterwards
	 *
	 * A client (`lattice daemon stop`) asked the daemon to end, or its
	 * socket was removed and nobody can reach it.  The program that runs
	 * it ends its main loop.
	 */
	signals[SIGNAL_STOP_REQUESTED] = g_signal_new("stop-requested", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                              0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
	/**
	 * LatticeDaemon::open-window:
	 * @self: the daemon
	 * @activation_token: (nullable): the desktop's token for the click
	 *
	 * A window is asked for (the tray icon, a notification) and no
	 * connected client has one: the program that runs the daemon starts
	 * one.  It shows the room that was asked for once it connects.
	 */
	signals[SIGNAL_OPEN_WINDOW] = g_signal_new("open-window", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeDaemon::clients-changed:
	 * @self: the daemon
	 *
	 * A client connected or went (lattice_daemon_get_n_clients()).
	 */
	signals[SIGNAL_CLIENTS_CHANGED] = g_signal_new("clients-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                               0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_daemon_init(
	LatticeDaemon *self
){
	self->peers = g_ptr_array_new();
	self->watches = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_watch_free);
	self->asking = g_ptr_array_new_with_free_func(g_object_unref);
	self->shows = g_ptr_array_new_with_free_func(plugin_show_free);
}

/**
 * lattice_daemon_new:
 * @app: the client core whose accounts are served, nothing loaded yet
 *
 * The caller holds the lock on the account store
 * (lattice_instance_lock()): the daemon opens it.
 *
 * Returns: (transfer full): a daemon; lattice_daemon_start() starts it
 */
LatticeDaemon *
lattice_daemon_new(
	LatticeApp *app
){
	LatticeDaemon *self;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	self = g_object_new(LATTICE_TYPE_DAEMON, NULL);
	self->app = g_object_ref(app);
	self->path = lattice_ipc_socket_path(lattice_account_manager_get_data_dir(lattice_app_get_accounts(app)));
	/* before any model is made: they record what they are fed */
	lattice_timeline_journal_set_enabled(TRUE);
	return self;
}

LatticeApp *
lattice_daemon_get_app_internal(
	LatticeDaemon *self
){
	return self->app;
}

/**
 * lattice_daemon_get_socket_path:
 * @self: a #LatticeDaemon
 *
 * Returns: where clients connect
 */
const gchar *
lattice_daemon_get_socket_path(
	LatticeDaemon *self
){
	g_return_val_if_fail(LATTICE_IS_DAEMON(self), NULL);
	return self->path;
}

/**
 * lattice_daemon_get_n_clients:
 * @self: a #LatticeDaemon
 *
 * Returns: how many clients are connected
 */
guint
lattice_daemon_get_n_clients(
	LatticeDaemon *self
){
	guint n = 0;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DAEMON(self), 0);
	for (i = 0; i < self->peers->len; i++)
		n += ((LatticePeer *)self->peers->pdata[i])->greeted ? 1 : 0;
	return n;
}

/* ── the clients ─────────────────────────────────────────────────────── */

void
lattice_daemon_broadcast_internal(
	LatticeDaemon *self,
	const gchar   *event,
	JsonObject    *params
){
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->greeted)
			lattice_ipc_link_notify(peer->link, event, json_object_ref(params));
	}
	json_object_unref(params);
}

void
lattice_daemon_send_rooms_internal(
	LatticeDaemon *self,
	LatticeWatch  *watch
){
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->greeted)
			lattice_watch_send_rooms(watch, peer);
	}
}

/*
 * update_lock:
 *
 * Notifications say nothing about a message while the app lock is closed.
 * Every client has its own lock, so one that is closed is enough: the user
 * asked for silence there, and a notification shows on the same screen.
 * With no client connected the daemon's own lock (the same options and
 * idle clock) decides.
 */
static void
update_lock(
	LatticeDaemon *self
){
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);
	gboolean locked = FALSE;
	guint clients = 0;
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (!peer->greeted)
			continue;
		clients++;
		locked = locked || peer->locked;
		if (peer->active && !peer->locked)
			lattice_app_lock_report_activity(lock);
	}
	if (clients == 0)
		locked = lattice_app_lock_get_locked(lock);
	lattice_account_manager_set_content_locked_internal(lattice_app_get_accounts(self->app), locked);
}

static void
on_own_lock(
	GObject    *lock,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)lock;
	(void)pspec;
	update_lock(user_data);
}

/* Presence: online while the user is at any client. */
static void
update_active(
	LatticeDaemon *self
){
	gboolean active = FALSE;
	gboolean library = FALSE;
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		active = active || (peer->greeted && peer->active);
		library = library || (peer->greeted && peer->library);
	}
	for (i = 0; i < self->watches->len; i++)
		lattice_account_set_user_active(lattice_watch_get_account(self->watches->pdata[i]), active);
	if (self->notifier != NULL)
		lattice_daemon_notifier_set_watched(self->notifier, library);
}

gboolean
lattice_daemon_is_shown_internal(
	LatticeDaemon         *self,
	LatticeHost           *but,
	LatticeWidgetInstance *widget
){
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->host != but && lattice_daemon_host_shows(peer->host, widget))
			return TRUE;
	}
	return FALSE;
}

/*
 * send_shows:
 *
 * What the plugins here have to show goes to one client that can: the one
 * the user is at, else any whose lock is open.  Until there is one it
 * waits.
 */
static void
send_shows(
	LatticeDaemon *self
){
	LatticePeer *to = NULL;
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->greeted && peer->told && peer->library && !peer->locked && (to == NULL || (peer->active && !to->active)))
			to = peer;
	}
	if (to == NULL)
		return;
	for (i = 0; i < self->shows->len; i++)
	{
		PluginShow *show = self->shows->pdata[i];
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "id", show->id);
		lattice_ipc_set_string(params, "title", show->title);
		lattice_ipc_set_string(params, "text", show->text);
		lattice_ipc_link_notify(to->link, "plugins.show", params);
	}
	g_ptr_array_set_size(self->shows, 0);
}

/*
 * on_plugin_show:
 *
 * A plugin's timer that ran here (a digest) has text to read.  A client
 * that follows the plugins is told by its host (lattice-daemon-host.c).
 */
static void
on_plugin_show(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *text,
	gpointer              user_data
){
	LatticeDaemon *self = user_data;
	PluginShow *show;
	guint i;

	(void)manager;
	for (i = 0; i < self->peers->len; i++)
	{
		if (lattice_daemon_host_follows_plugins(((LatticePeer *)self->peers->pdata[i])->host) &&
		    !lattice_app_lock_get_locked(lattice_app_get_app_lock(self->app)))
			return;
	}
	/* a newer one of the same plugin takes the place of the older */
	for (i = self->shows->len; i > 0; i--)
	{
		if (g_strcmp0(((PluginShow *)self->shows->pdata[i - 1])->id, plugin_id) == 0)
			g_ptr_array_remove_index(self->shows, i - 1);
	}
	if (self->shows->len >= MAX_SHOWS)
		g_ptr_array_remove_index(self->shows, 0);
	show = g_new0(PluginShow, 1);
	show->id = g_strdup(plugin_id);
	show->title = g_strdup(title);
	show->text = g_strdup(text);
	g_ptr_array_add(self->shows, show);
	send_shows(self);
}

void
lattice_daemon_peer_changed_internal(
	LatticeDaemon *self,
	LatticePeer   *peer
){
	(void)peer;
	update_lock(self);
	update_active(self);
	send_shows(self);
}

static void
peer_free(
	LatticePeer *peer
){
	g_signal_handlers_disconnect_by_data(peer->link, peer);
	/* a call that is still being worked on keeps the link, not the daemon */
	lattice_ipc_link_set_before_answer(peer->link, NULL, NULL);
	lattice_ipc_link_close(peer->link);
	g_object_unref(peer->link);
	lattice_daemon_host_free(peer->host);
	g_hash_table_unref(peer->media);
	g_hash_table_unref(peer->reaches);
	g_hash_table_remove_all(peer->attempts);
	g_hash_table_unref(peer->attempts);
	g_free(peer->name);
	g_free(peer->focus);
	g_free(peer);
}

static void
on_peer_closed(
	LatticeIpcLink *link,
	gpointer        user_data
){
	LatticePeer *peer = user_data;
	LatticeDaemon *self = peer->daemon;
	guint i;

	(void)link;
	for (i = 0; i < self->watches->len; i++)
		lattice_watch_drop_peer(self->watches->pdata[i], peer);
	g_ptr_array_remove(self->peers, peer);
	peer_free(peer);
	update_lock(self);
	update_active(self);
	g_signal_emit(self, signals[SIGNAL_CLIENTS_CHANGED], 0);
}

static gboolean
on_peer_call(
	LatticeIpcLink *link,
	gpointer        call,
	gpointer        user_data
){
	(void)link;
	return lattice_daemon_methods_run(user_data, call);
}

/* What is waiting to be told is told before an answer: who asked for
 * older messages finds them when the answer comes. */
static void
flush_watches(
	gpointer user_data
){
	LatticeDaemon *self = user_data;
	guint i;

	for (i = 0; self->watches != NULL && i < self->watches->len; i++)
		lattice_watch_flush(self->watches->pdata[i]);
}

static gboolean
on_incoming(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	LatticeDaemon *self = user_data;
	g_autoptr(GError) error = NULL;
	LatticePeer *peer;

	(void)service;
	(void)source;
	if (!lattice_ipc_link_check_peer(connection, &error))
	{
		g_warning("daemon: refused a connection: %s", error->message);
		return TRUE;
	}
	if (self->peers->len >= MAX_PEERS)
	{
		g_warning("daemon: refused a connection: %u clients are connected", self->peers->len);
		return TRUE;
	}
	peer = g_new0(LatticePeer, 1);
	peer->daemon = self;
	peer->link = lattice_ipc_link_new(connection);
	peer->media = g_hash_table_new_full(NULL, NULL, NULL, (GDestroyNotify)g_bytes_unref);
	lattice_ipc_link_set_before_answer(peer->link, flush_watches, self);
	peer->attempts = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, lattice_daemon_qr_free);
	peer->reaches = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, lattice_daemon_reach_free);
	peer->host = lattice_daemon_host_new(peer);
	g_ptr_array_add(self->peers, peer);
	g_signal_connect(peer->link, "call", G_CALLBACK(on_peer_call), peer);
	g_signal_connect(peer->link, "closed", G_CALLBACK(on_peer_closed), peer);
	lattice_ipc_link_start(peer->link);
	return TRUE;
}

typedef struct
{
	LatticeDaemon  *daemon;  /* ref */
	LatticeIpcLink *link;    /* ref */
} Greeting;

static LatticePeer *
find_peer(
	LatticeDaemon  *self,
	LatticeIpcLink *link
){
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->link == link)
			return peer;
	}
	return NULL;
}

/* After the answer to hello: the rooms, and what waited for a client. */
static gboolean
on_greeted(
	gpointer user_data
){
	Greeting *greeting = user_data;
	LatticeDaemon *self = greeting->daemon;
	LatticePeer *peer = find_peer(self, greeting->link);
	guint i;

	if (peer == NULL)
		return G_SOURCE_REMOVE;
	/* what waits for everybody goes first, so nothing old follows */
	for (i = 0; i < self->watches->len; i++)
		lattice_watch_flush(self->watches->pdata[i]);
	peer->settled = TRUE;
	for (i = 0; i < self->watches->len; i++)
		lattice_watch_send_rooms(self->watches->pdata[i], peer);
	for (i = 0; i < self->asking->len; i++)
	{
		if (!((Question *)g_task_get_task_data(self->asking->pdata[i]))->one)
			ask_peer(self, peer, self->asking->pdata[i]);
	}
	if (peer->window && self->present_room != NULL)
	{
		JsonObject *params = json_object_new();

		lattice_ipc_set_string(params, "account", self->present_account);
		lattice_ipc_set_string(params, "room", self->present_room);
		lattice_ipc_link_notify(peer->link, "window.show", params);
		g_clear_pointer(&self->present_account, g_free);
		g_clear_pointer(&self->present_room, g_free);
	}
	update_lock(self);
	update_active(self);
	g_signal_emit(self, signals[SIGNAL_CLIENTS_CHANGED], 0);
	return G_SOURCE_REMOVE;
}

static void
greeting_free(
	gpointer data
){
	Greeting *greeting = data;

	g_object_unref(greeting->link);
	g_object_unref(greeting->daemon);
	g_free(greeting);
}

static JsonArray *
describe_accounts(
	LatticeDaemon *self
){
	JsonArray *accounts = json_array_new();
	guint i;

	for (i = 0; i < self->watches->len; i++)
		json_array_add_object_element(accounts, lattice_watch_describe(self->watches->pdata[i]));
	return accounts;
}

JsonObject *
lattice_daemon_greet_internal(
	LatticeDaemon *self,
	LatticePeer   *peer
){
	JsonObject *object = json_object_new();
	LatticeAccount *active = lattice_account_manager_get_active(lattice_app_get_accounts(self->app));
	Greeting *greeting = g_new0(Greeting, 1);

	json_object_set_int_member(object, "protocol", LATTICE_IPC_VERSION);
	json_object_set_string_member(object, "version", lattice_get_version());
	json_object_set_array_member(object, "accounts", describe_accounts(self));
	/* not yet: accounts.loaded follows.  Until then "no account" does not
	 * mean the user has none */
	json_object_set_boolean_member(object, "loaded", self->loaded);
	lattice_ipc_set_string(object, "error", self->load_error);
	/* a client's app lock checks the store's passphrase with it */
	lattice_ipc_set_string(object, "verifier", lattice_account_manager_get_passphrase_verifier_internal(
		lattice_app_get_accounts(self->app)));
	if (active != NULL)
		lattice_ipc_set_string(object, "active", lattice_account_get_user_id(active));
	/* the rooms after the answer, on the same connection */
	greeting->daemon = g_object_ref(self);
	greeting->link = g_object_ref(peer->link);
	g_idle_add_full(G_PRIORITY_DEFAULT, on_greeted, greeting, greeting_free);
	return object;
}

/* For `lattice daemon status`: nothing of a message, no room names. */
JsonObject *
lattice_daemon_describe_internal(
	LatticeDaemon *self
){
	JsonObject *object = json_object_new();
	JsonArray *clients = json_array_new();
	guint i;

	json_object_set_string_member(object, "version", lattice_get_version());
	json_object_set_int_member(object, "protocol", LATTICE_IPC_VERSION);
	lattice_ipc_set_string(object, "id", self->id);
	json_object_set_int_member(object, "pid", (gint64)getpid());
	json_object_set_int_member(object, "uptime_s", (g_get_monotonic_time() - self->started) / G_USEC_PER_SEC);
	json_object_set_string_member(object, "socket", self->path);
	json_object_set_array_member(object, "accounts", describe_accounts(self));
	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->greeted)
			json_array_add_string_element(clients, peer->name);
	}
	json_object_set_array_member(object, "clients", clients);
	return object;
}

/* ── the accounts ────────────────────────────────────────────────────── */

LatticeWatch *
lattice_daemon_find_watch_internal(
	LatticeDaemon  *self,
	JsonObject     *params,
	GError        **error
){
	const gchar *user_id = lattice_ipc_get_string(params, "account");
	LatticeAccount *active;
	guint i;

	/* a script need not say which one when it means the usual one */
	if (user_id == NULL)
	{
		active = lattice_account_manager_get_active(lattice_app_get_accounts(self->app));
		user_id = active != NULL ? lattice_account_get_user_id(active) : NULL;
	}
	for (i = 0; user_id != NULL && i < self->watches->len; i++)
	{
		LatticeWatch *watch = self->watches->pdata[i];

		if (g_strcmp0(lattice_account_get_user_id(lattice_watch_get_account(watch)), user_id) == 0)
			return watch;
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no such account");
	return NULL;
}

/* The accounts changed: watches for the new ones, none for those gone. */
static void
on_accounts_changed(
	GListModel *accounts,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeDaemon *self = user_data;
	g_autoptr(GPtrArray) kept = NULL;
	JsonObject *params;
	guint i;
	guint j;

	(void)position;
	(void)removed;
	(void)added;
	/* in the list's order, reusing what is there */
	kept = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_watch_free);
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeWatch *watch = NULL;

		for (j = 0; j < self->watches->len && watch == NULL; j++)
		{
			if (lattice_watch_get_account(self->watches->pdata[j]) == account)
				watch = g_ptr_array_steal_index(self->watches, j);
		}
		if (watch != NULL)
			g_ptr_array_add(kept, watch);
		else
		{
			watch = lattice_watch_new(self, account);
			g_ptr_array_add(kept, watch);
		}
	}
	/* the last of those that went (it was signed out) is told before it is
	 * gone; then the old array frees them */
	for (i = 0; i < self->watches->len; i++)
		lattice_watch_flush(self->watches->pdata[i]);
	g_ptr_array_unref(self->watches);
	self->watches = g_steal_pointer(&kept);
	params = json_object_new();
	json_object_set_array_member(params, "accounts", describe_accounts(self));
	lattice_daemon_broadcast_internal(self, "accounts.changed", params);
	for (i = 0; i < self->watches->len; i++)
		lattice_daemon_send_rooms_internal(self, self->watches->pdata[i]);
	update_active(self);
}

static void on_loaded(GObject *source, GAsyncResult *result, gpointer user_data);

static void
load_accounts(
	LatticeDaemon *self
){
	lattice_account_manager_load_async(lattice_app_get_accounts(self->app), NULL, on_loaded, g_object_ref(self));
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeDaemon) self = user_data;
	g_autoptr(GError) error = NULL;
	LatticeAccount *active;
	JsonObject *params;
	guint i;

	lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	if (!self->running)
		return;
	/* a wrong passphrase is asked for again */
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_DENIED))
	{
		load_accounts(self);
		return;
	}
	if (error != NULL)
	{
		g_warning("daemon: the accounts did not load: %s", error->message);
		self->load_error = g_strdup(error->message);
	}
	self->loaded = TRUE;
	for (i = 0; i < self->watches->len; i++)
		lattice_watch_flush(self->watches->pdata[i]);
	params = json_object_new();
	json_object_set_array_member(params, "accounts", describe_accounts(self));
	active = lattice_account_manager_get_active(LATTICE_ACCOUNT_MANAGER(source));
	if (active != NULL)
		lattice_ipc_set_string(params, "active", lattice_account_get_user_id(active));
	lattice_ipc_set_string(params, "error", self->load_error);
	lattice_daemon_broadcast_internal(self, "accounts.loaded", params);
}

/* ── a passphrase or password, asked in a client ─────────────────────────
 *
 * What one client's call needs (the password that confirms a change, the
 * passphrase for its sign-in) is asked in that client, and cancelled when
 * its user cancels.  What the daemon itself needs, the store's passphrase
 * at the start, is asked of all of them until one answers. */


typedef struct
{
	GTask *task;     /* ref */
} Asked;

static void
on_passphrase(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Asked *asked = user_data;
	g_autoptr(GTask) task = asked->task;
	LatticeDaemon *self = g_task_get_source_object(task);
	g_autoptr(JsonObject) reply = NULL;
	const gchar *passphrase;
	gchar *copy;

	reply = lattice_ipc_link_request_finish(LATTICE_IPC_LINK(source), result, NULL);
	passphrase = reply != NULL ? lattice_ipc_get_string(reply, "passphrase") : NULL;
	/* cancelled there, or that client went: another may still answer, and
	 * the next one that connects is asked */
	if (passphrase == NULL)
	{
		if (((Question *)g_task_get_task_data(task))->one && g_ptr_array_remove(self->asking, task))
			g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
		return;
	}
	copy = g_strdup(passphrase);
	/* the message's own copy goes at once */
	matrix_secure_wipe((gpointer)passphrase, strlen(passphrase));
	if (!g_ptr_array_remove(self->asking, task))
	{
		lattice_secret_free(copy);
		return;
	}
	g_cancellable_cancel(((Question *)g_task_get_task_data(task))->answered);
	g_task_return_pointer(task, copy, (GDestroyNotify)lattice_secret_free);
}

static void
question_free(
	gpointer data
){
	Question *question = data;

	g_free(question->title);
	g_free(question->detail);
	g_object_unref(question->answered);
	g_free(question);
}

static void
ask_peer(
	LatticeDaemon *self,
	LatticePeer   *peer,
	GTask         *task
){
	Question *question = g_task_get_task_data(task);
	JsonObject *params = json_object_new();
	Asked *asked = g_new0(Asked, 1);

	(void)self;
	lattice_ipc_set_string(params, "title", question->title);
	lattice_ipc_set_string(params, "detail", question->detail);
	json_object_set_boolean_member(params, "create", question->create);
	asked->task = g_object_ref(task);
	lattice_ipc_link_request_async(peer->link, "passphrase.ask", params, question->answered, on_passphrase, asked);
}

static void
prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *detail,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeDaemon *self = LATTICE_DAEMON(prompt);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	Question *question = g_new0(Question, 1);
	guint i;

	question->title = g_strdup(title);
	question->detail = g_strdup(detail);
	question->create = create;
	question->answered = g_cancellable_new();
	g_task_set_task_data(task, question, question_free);
	/* kept until a client answers: one connects sooner or later */
	g_ptr_array_add(self->asking, task);
	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (lattice_ipc_link_is_serving(peer->link, cancellable))
		{
			question->one = TRUE;
			ask_peer(self, peer, task);
			return;
		}
	}
	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		/* the others are asked when they have settled */
		if (peer->settled)
			ask_peer(self, peer, task);
	}
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_daemon_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

/* The store was opened: the clients' app locks can check the passphrase. */
static void
on_verifier_known(
	LatticeAccountManager *manager,
	const gchar           *what,
	gpointer               user_data
){
	JsonObject *params;

	if (strcmp(what, "known") != 0)
		return;
	params = json_object_new();
	lattice_ipc_set_string(params, "verifier", lattice_account_manager_get_passphrase_verifier_internal(manager));
	lattice_daemon_broadcast_internal(LATTICE_DAEMON(user_data), "lock.verifier", params);
}

/* ── the window ──────────────────────────────────────────────────────── */

/**
 * lattice_daemon_present:
 * @self: a #LatticeDaemon
 * @account_id: (nullable): whose room
 * @room_id: (nullable): the room to open, or %NULL for just the window
 * @activation_token: (nullable): the desktop's token for the click
 *
 * Brings a client's window up.  Without a connected one
 * #LatticeDaemon::open-window asks for a new one.
 */
void
lattice_daemon_present(
	LatticeDaemon *self,
	const gchar   *account_id,
	const gchar   *room_id,
	const gchar   *activation_token
){
	guint i;

	g_return_if_fail(LATTICE_IS_DAEMON(self));
	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];
		JsonObject *params;

		if (!peer->greeted || !peer->window)
			continue;
		params = json_object_new();
		lattice_ipc_set_string(params, "account", account_id);
		lattice_ipc_set_string(params, "room", room_id);
		lattice_ipc_set_string(params, "token", activation_token);
		lattice_ipc_link_notify(peer->link, "window.show", params);
		return;
	}
	g_free(self->present_account);
	g_free(self->present_room);
	self->present_account = g_strdup(account_id);
	self->present_room = g_strdup(room_id);
	g_signal_emit(self, signals[SIGNAL_OPEN_WINDOW], 0, activation_token);
}

void
lattice_daemon_request_stop_internal(
	LatticeDaemon *self,
	gboolean       restart
){
	g_signal_emit(self, signals[SIGNAL_STOP_REQUESTED], 0, restart);
}

/* Whether a client shows this room to a user who is there. */
static gboolean
shows_room(
	const gchar *account_id,
	const gchar *room_id,
	gpointer     user_data
){
	LatticeDaemon *self = user_data;
	g_autofree gchar *focus = g_strdup_printf("%s\n%s", account_id, room_id);
	guint i;

	for (i = 0; i < self->peers->len; i++)
	{
		LatticePeer *peer = self->peers->pdata[i];

		if (peer->greeted && peer->active && !peer->locked && g_strcmp0(peer->focus, focus) == 0)
			return TRUE;
	}
	return FALSE;
}

static void
open_room(
	const gchar *account_id,
	const gchar *room_id,
	const gchar *token,
	gpointer     user_data
){
	lattice_daemon_present(user_data, account_id, room_id, token);
}

/* Our socket's file went (the runtime directory was cleared at the end of
 * the session, somebody removed it): nobody can connect or even ask us to
 * stop any more, so there is nothing left to run for.  Its folder is
 * watched: macOS cannot watch a socket. */
static void
on_socket_file(
	GFileMonitor      *monitor,
	GFile             *file,
	GFile             *other,
	GFileMonitorEvent  event,
	gpointer           user_data
){
	LatticeDaemon *self = user_data;
	g_autoptr(GFile) socket = g_file_new_for_path(self->path);

	(void)monitor;
	(void)other;
	if (event != G_FILE_MONITOR_EVENT_DELETED || !self->running)
		return;
	/* the socket, or the folder with it */
	if (!g_file_equal(file, socket) && !g_file_has_prefix(socket, file))
		return;
	g_warning("daemon: the socket %s was removed; stopping", self->path);
	g_signal_emit(self, signals[SIGNAL_STOP_REQUESTED], 0, FALSE);
}

/* ── starting and stopping ───────────────────────────────────────────── */

/* Listens on the socket.  A file left by a daemon that crashed is in the
 * way; the store's lock is ours, so nobody listens on it any more. */
/* The pictures of a call a daemon left when it was killed: next to the
 * socket, and nobody else's, as the store's lock is held. */
static void
remove_old_frames(
	const gchar *socket_path
){
	g_autofree gchar *dir = g_path_get_dirname(socket_path);
	g_autofree gchar *base = g_path_get_basename(socket_path);
	g_autofree gchar *prefix = g_strconcat(base, ".frame-", NULL);
	g_autoptr(GDir) entries = g_dir_open(dir, 0, NULL);
	const gchar *name;

	while (entries != NULL && (name = g_dir_read_name(entries)) != NULL)
	{
		if (g_str_has_prefix(name, prefix))
		{
			g_autofree gchar *path = g_build_filename(dir, name, NULL);

			g_unlink(path);
		}
	}
}

static gboolean
listen_on_socket(
	LatticeDaemon  *self,
	GError        **error
){
	g_autofree gchar *dir = g_path_get_dirname(self->path);
	g_autoptr(GSocketAddress) address = NULL;
	struct stat info;
	mode_t old;
	gboolean ok;

#ifdef G_OS_WIN32
	/* no client could be checked (lattice_ipc_link_check_peer()) */
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "There is no lattice daemon on Windows");
	return FALSE;
#endif
	if (g_mkdir_with_parents(dir, 0700) != 0 || lstat(dir, &info) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot make %s: %s", dir, g_strerror(saved));
		return FALSE;
	}
	/* a link, or somebody else's directory: not a place for a socket */
	if (!S_ISDIR(info.st_mode) || info.st_uid != getuid())
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "%s is not this user's directory", dir);
		return FALSE;
	}
	if ((info.st_mode & 0077) != 0 && chmod(dir, 0700) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot close %s to others: %s", dir, g_strerror(saved));
		return FALSE;
	}
	if (lstat(self->path, &info) == 0 && S_ISSOCK(info.st_mode))
		g_unlink(self->path);
	remove_old_frames(self->path);
	address = g_unix_socket_address_new(self->path);
	self->service = g_socket_service_new();
	/* made closed to others, not closed afterwards */
	old = umask(0177);
	ok = g_socket_listener_add_address(G_SOCKET_LISTENER(self->service), address, G_SOCKET_TYPE_STREAM,
	                                   G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, error);
	umask(old);
	if (!ok)
	{
		g_clear_object(&self->service);
		return FALSE;
	}
	g_signal_connect(self->service, "incoming", G_CALLBACK(on_incoming), self);
	return TRUE;
}

/**
 * lattice_daemon_start:
 * @self: a #LatticeDaemon
 * @error: return location for a #GError
 *
 * Listens for clients and loads the accounts.  Clients may connect at
 * once; the accounts appear in them as they load.
 *
 * Returns: %TRUE once clients can connect
 */
gboolean
lattice_daemon_start(
	LatticeDaemon  *self,
	GError        **error
){
	LatticeAccountManager *manager;

	g_return_val_if_fail(LATTICE_IS_DAEMON(self), FALSE);
	g_return_val_if_fail(!self->running, FALSE);
	if (!listen_on_socket(self, error))
		return FALSE;
	self->running = TRUE;
	self->started = g_get_monotonic_time();
	g_free(self->id);
	self->id = g_uuid_string_random();
	manager = lattice_app_get_accounts(self->app);

	/* a session bus is nice to have: without one there is no notification */
	if (self->bus == NULL)
		self->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	self->notifier = lattice_daemon_notifier_new(self->bus, shows_room, open_room, self);
	lattice_app_set_notifier(self->app, LATTICE_NOTIFIER(self->notifier));
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(self));
	g_signal_connect(lattice_app_get_app_lock(self->app), "notify::locked", G_CALLBACK(on_own_lock), self);

	self->accounts_id = g_signal_connect(lattice_account_manager_get_accounts(manager), "items-changed",
	                                     G_CALLBACK(on_accounts_changed), self);
	on_accounts_changed(lattice_account_manager_get_accounts(manager), 0, 0, 0, self);

	g_signal_connect_object(lattice_app_get_accounts(self->app), "passphrase-gate", G_CALLBACK(on_verifier_known), self,
	                        0);
	g_signal_connect_object(lattice_app_get_plugins(self->app), "show", G_CALLBACK(on_plugin_show), self, 0);
	/* the message_received hooks of plugins run here, once per message */
	lattice_plugin_manager_load_all(lattice_app_get_plugins(self->app));

	{
		g_autoptr(GFile) file = g_file_new_for_path(self->path);
		g_autoptr(GFile) folder = g_file_get_parent(file);

		self->socket_watch = g_file_monitor_directory(folder, G_FILE_MONITOR_NONE, NULL, NULL);
		if (self->socket_watch != NULL)
			g_signal_connect(self->socket_watch, "changed", G_CALLBACK(on_socket_file), self);
	}
	load_accounts(self);
	g_socket_service_start(self->service);
	return TRUE;
}

static gboolean
close_listener(
	gpointer user_data
){
	g_socket_listener_close(G_SOCKET_LISTENER(user_data));
	return G_SOURCE_REMOVE;
}

/**
 * lattice_daemon_shutdown:
 * @self: a #LatticeDaemon
 *
 * Says goodbye to the clients, stops the accounts and takes the socket
 * away.  Nothing is lost: what is not sent yet stays in the store.
 */
void
lattice_daemon_shutdown(
	LatticeDaemon *self
){
	LatticeAccountManager *manager;

	g_return_if_fail(LATTICE_IS_DAEMON(self));
	if (!self->running)
		return;
	self->running = FALSE;
	manager = lattice_app_get_accounts(self->app);
	/* before we remove it ourselves */
	if (self->socket_watch != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->socket_watch, self);
		g_file_monitor_cancel(self->socket_watch);
	}
	g_clear_object(&self->socket_watch);
	g_socket_service_stop(self->service);
	g_signal_handlers_disconnect_by_data(self->service, self);
	/* closed once the main loop has let go of the stopped accept: see
	 * lattice_ipc_link_close() */
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, close_listener, g_steal_pointer(&self->service), g_object_unref);
	g_unlink(self->path);
	while (self->peers->len > 0)
		lattice_ipc_link_close(((LatticePeer *)self->peers->pdata[0])->link);
	g_clear_signal_handler(&self->accounts_id, lattice_account_manager_get_accounts(manager));
	g_signal_handlers_disconnect_by_data(lattice_app_get_app_lock(self->app), self);
	g_ptr_array_set_size(self->watches, 0);
	while (self->asking->len > 0)
	{
		g_autoptr(GTask) task = g_ptr_array_steal_index(self->asking, 0);

		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "the daemon stops");
	}
	lattice_app_set_notifier(self->app, NULL);
	lattice_account_manager_set_secret_prompt(manager, NULL);
	if (self->notifier != NULL)
		lattice_daemon_notifier_detach(self->notifier);
	g_clear_object(&self->notifier);
	lattice_account_manager_stop_all(manager);
}
