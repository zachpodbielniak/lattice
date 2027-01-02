/* lattice-daemon-client.c - being a client of the lattice daemon
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_daemon_client_attach() makes a LatticeApp a client: it connects
 * to the daemon of its account store, starting one when none runs, and
 * from then on the app's LatticeAccountManager lists the daemon's accounts
 * instead of opening the store.  Everything a frontend calls stays the
 * same; docs/architecture/daemon.org lists what a client cannot do yet.
 *
 * Starting.  The store's lock (lattice_instance_lock()) decides who is the
 * daemon, so two clients that start at the same moment cannot make two:
 * one of the daemons gets the lock, the other ends, and both clients wait
 * for the socket.
 *
 * When the connection is lost the accounts go offline, with the reason,
 * and the client looks for a daemon again; it does not start one, because
 * somebody may just have stopped it.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "core/lattice-app-groups-private.h"
#include "ipc/lattice-remote-private.h"

#include <errno.h>
#include <gio/gunixsocketaddress.h>
#include <glib/gstdio.h>
#include <string.h>
#include <unistd.h>

#define UNIT "lattice-daemon.service"

/* how often a client that lost the daemon looks for it */
#define RECONNECT_S (2)

/* between two tries while a daemon starts */
#define START_POLL_MS (25)

struct _LatticeDaemonClient
{
	GObject                parent_instance;

	LatticeAccountManager *manager;     /* weak */
	gchar                 *path;
	gchar                 *name;
	gboolean               window;
	LatticeIpcLink        *link;        /* NULL while there is none */
	gboolean               greeted;
	gboolean               answered;     /* this user gave the store's passphrase */
	gboolean               loaded;       /* the manager has the daemon's accounts */
	GTask                 *loading;     /* lattice_account_manager_load_async() */
	LatticeAccount        *login;       /* the account signing in, or NULL */
	guint                  reconnect_id;
	GCancellable          *cancellable;

	/* what the daemon knows of this client, sent again after a reconnect */
	gboolean               locked;
	gboolean               active;
	gchar                 *focus_account;
	gchar                 *focus_room;
	GWeakRef               app;          /* whose client this is, if of an app */
};

G_DEFINE_FINAL_TYPE(LatticeDaemonClient, lattice_daemon_client, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_CONNECTED,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_SHOW_WINDOW,
	SIGNAL_QR_STATE,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void use_link(LatticeDaemonClient *self, GSocketConnection *connection);

GType
lattice_daemon_client_flags_get_type(void)
{
	static const GFlagsValue values[] = {
		{ LATTICE_DAEMON_CLIENT_NONE, "LATTICE_DAEMON_CLIENT_NONE", "none" },
		{ LATTICE_DAEMON_CLIENT_START, "LATTICE_DAEMON_CLIENT_START", "start" },
		{ LATTICE_DAEMON_CLIENT_WINDOW, "LATTICE_DAEMON_CLIENT_WINDOW", "window" },
		{ 0, NULL, NULL }
	};
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeDaemonClientFlags"), values));
	return (GType)id;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
drop_link(
	LatticeDaemonClient *self
){
	g_autoptr(LatticeIpcLink) link = g_steal_pointer(&self->link);

	if (link == NULL)
		return;
	g_signal_handlers_disconnect_by_data(link, self);
	lattice_ipc_link_close(link);
	self->greeted = FALSE;
}

static void
lattice_daemon_client_dispose(
	GObject *object
){
	LatticeDaemonClient *self = LATTICE_DAEMON_CLIENT(object);

	g_clear_handle_id(&self->reconnect_id, g_source_remove);
	g_cancellable_cancel(self->cancellable);
	drop_link(self);
	g_clear_object(&self->loading);
	g_clear_object(&self->login);
	g_clear_weak_pointer(&self->manager);
	G_OBJECT_CLASS(lattice_daemon_client_parent_class)->dispose(object);
}

static void
lattice_daemon_client_finalize(
	GObject *object
){
	LatticeDaemonClient *self = LATTICE_DAEMON_CLIENT(object);

	g_free(self->path);
	g_free(self->name);
	g_free(self->focus_account);
	g_free(self->focus_room);
	g_weak_ref_clear(&self->app);
	g_clear_object(&self->cancellable);
	G_OBJECT_CLASS(lattice_daemon_client_parent_class)->finalize(object);
}

static void
lattice_daemon_client_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	switch (prop_id)
	{
	case PROP_CONNECTED:
		g_value_set_boolean(value, lattice_daemon_client_get_connected(LATTICE_DAEMON_CLIENT(object)));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_daemon_client_class_init(
	LatticeDaemonClientClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_daemon_client_dispose;
	object_class->finalize = lattice_daemon_client_finalize;
	object_class->get_property = lattice_daemon_client_get_property;

	/**
	 * LatticeDaemonClient:connected:
	 *
	 * Whether the daemon is there.  While it is not, the accounts are
	 * offline and show what they had.
	 */
	props[PROP_CONNECTED] = g_param_spec_boolean("connected", NULL, NULL, FALSE,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeDaemonClient::show-window:
	 * @self: the client
	 * @account_id: (nullable): whose room
	 * @room_id: (nullable): the room to open, or %NULL for just the window
	 * @activation_token: (nullable): the desktop's token for the click
	 *
	 * The user wants to see the window: a click on the tray icon or on a
	 * notification.  Only a client with %LATTICE_DAEMON_CLIENT_WINDOW is
	 * asked.
	 */
	signals[SIGNAL_SHOW_WINDOW] = g_signal_new("show-window", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING,
	                                           G_TYPE_STRING);
	/* liblattice's own: how a QR sign-in goes (lattice-qr-login.c) */
	signals[SIGNAL_QR_STATE] = g_signal_new("qr-state", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                        NULL, G_TYPE_NONE, 1, G_TYPE_POINTER);
}

static void
lattice_daemon_client_init(
	LatticeDaemonClient *self
){
	self->cancellable = g_cancellable_new();
	self->active = TRUE;
	g_weak_ref_init(&self->app, NULL);
}

/**
 * lattice_daemon_client_get_connected:
 * @self: a #LatticeDaemonClient
 *
 * Returns: whether the daemon is there
 */
gboolean
lattice_daemon_client_get_connected(
	LatticeDaemonClient *self
){
	g_return_val_if_fail(LATTICE_IS_DAEMON_CLIENT(self), FALSE);
	return self->greeted;
}

/* ── asking the daemon ───────────────────────────────────────────────── */

/* Fails like a request that was sent and lost. */
static void
on_no_link(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	(void)result;
	(void)user_data;
}

void
lattice_daemon_client_request_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	const gchar         *method,
	JsonObject          *params,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	if (params == NULL)
		params = json_object_new();
	if (account != NULL)
		lattice_ipc_set_string(params, "account", lattice_account_get_user_id(account));
	if (self->link == NULL)
	{
		g_autoptr(GTask) task = g_task_new(self, cancellable, callback != NULL ? callback : on_no_link, user_data);

		json_object_unref(params);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon is not running");
		return;
	}
	lattice_ipc_link_request_async(self->link, method, params, cancellable, callback, user_data);
}

JsonObject *
lattice_daemon_client_finish_internal(
	GAsyncResult  *result,
	GError       **error
){
	/* a GTask of the link, or of the client when there was no link */
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_state_told(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(JsonObject) reply = lattice_daemon_client_finish_internal(result, NULL);

	(void)source;
	(void)user_data;
}

static void
tell_state(
	LatticeDaemonClient *self
){
	JsonObject *params;

	/* once greeted: hello comes first, and tells it again */
	if (!self->greeted)
		return;
	params = json_object_new();
	json_object_set_boolean_member(params, "locked", self->locked);
	json_object_set_boolean_member(params, "active", self->active);
	json_object_set_string_member(params, "focus_account", self->focus_account != NULL ? self->focus_account : "");
	json_object_set_string_member(params, "focus_room", self->focus_room != NULL ? self->focus_room : "");
	lattice_daemon_client_request_internal(self, NULL, "client.state", params, self->cancellable, on_state_told, NULL);
}

void
lattice_daemon_client_set_locked_internal(
	LatticeDaemonClient *self,
	gboolean             locked
){
	if (self->locked == locked)
		return;
	self->locked = locked;
	tell_state(self);
}

void
lattice_daemon_client_set_active_internal(
	LatticeDaemonClient *self,
	gboolean             active
){
	if (self->active == active)
		return;
	self->active = active;
	tell_state(self);
}

void
lattice_daemon_client_set_focus_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	const gchar         *room_id
){
	if (g_strcmp0(self->focus_room, room_id) == 0 &&
	    g_strcmp0(self->focus_account, lattice_account_get_user_id(account)) == 0)
		return;
	g_free(self->focus_account);
	g_free(self->focus_room);
	self->focus_account = g_strdup(lattice_account_get_user_id(account));
	self->focus_room = g_strdup(room_id);
	tell_state(self);
}

/* ── signing in ──────────────────────────────────────────────────────── */

static void
on_login(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(LatticeAccount) account = g_object_ref(g_task_get_source_object(task));
	g_autoptr(LatticeDaemonClient) self = g_object_ref(g_task_get_task_data(task));
	g_autoptr(JsonObject) reply = NULL;
	LatticeAccount *known;
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (self->login == account)
		g_clear_object(&self->login);
	if (reply == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	if (self->manager != NULL && lattice_account_get_user_id(account) == NULL)
	{
		/* the daemon had this user already (a session that had ended):
		 * the account that is there has the rooms, this one takes them */
		known = lattice_account_manager_lookup(self->manager, lattice_ipc_get_string(reply, "user_id"));
		lattice_account_apply_state_internal(account, lattice_ipc_get_object(reply, "state"));
		if (known != NULL && known != account)
			lattice_account_take_remote_internal(account, known);
		else
			lattice_account_set_remote_internal(account, self);
	}
	if (self->manager != NULL)
		lattice_account_manager_account_signed_in_internal(self->manager, account);
	g_task_return_boolean(task, TRUE);
}

void
lattice_daemon_client_login_internal(
	LatticeDaemonClient *self,
	LatticeAccount      *account,
	GTask               *task,
	const gchar         *how,
	const gchar         *user,
	const gchar         *password,
	const gchar         *idp
){
	JsonObject *params;

	if (self->login != NULL || lattice_account_get_signed_in(account))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "already signed in or signing in");
		g_object_unref(task);
		return;
	}
	self->login = g_object_ref(account);
	g_task_set_task_data(task, g_object_ref(self), g_object_unref);
	params = json_object_new();
	lattice_ipc_set_string(params, "homeserver", lattice_account_get_homeserver(account));
	lattice_ipc_set_string(params, "how", how);
	lattice_ipc_set_string(params, "user", user);
	lattice_ipc_set_string(params, "password", password);
	lattice_ipc_set_string(params, "idp", idp);
	lattice_daemon_client_request_internal(self, NULL, "account.login", params, g_task_get_cancellable(task), on_login,
	                                       task);
}

/* ── events and questions ────────────────────────────────────────────── */

static void
finish_loading(
	LatticeDaemonClient *self,
	const gchar         *error
){
	g_autoptr(GTask) task = g_steal_pointer(&self->loading);

	if (task == NULL)
		return;
	if (error != NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", error);
	else
	{
		self->loaded = TRUE;
		g_task_return_boolean(task, TRUE);
	}
}

static void
take_accounts(
	LatticeDaemonClient *self,
	JsonObject          *params
){
	JsonArray *accounts = lattice_ipc_get_array(params, "accounts");
	guint i;

	if (accounts == NULL || self->manager == NULL)
		return;
	/* an account nobody here knows while one signs in: that is the one */
	for (i = 0; self->login != NULL && i < json_array_get_length(accounts); i++)
	{
		JsonNode *node = json_array_get_element(accounts, i);
		JsonObject *state = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *user_id = lattice_ipc_get_string(state, "user_id");

		if (user_id == NULL || lattice_account_manager_lookup(self->manager, user_id) != NULL ||
		    lattice_account_get_user_id(self->login) != NULL)
			continue;
		lattice_account_apply_state_internal(self->login, state);
		lattice_account_set_remote_internal(self->login, self);
		lattice_account_manager_account_signed_in_internal(self->manager, self->login);
	}
	lattice_account_manager_apply_accounts_internal(self->manager, accounts, lattice_ipc_get_string(params, "active"));
}

static void
on_event(
	LatticeIpcLink *link,
	const gchar    *event,
	JsonObject     *params,
	gpointer        user_data
){
	g_autoptr(LatticeDaemonClient) self = g_object_ref(LATTICE_DAEMON_CLIENT(user_data));
	const gchar *user_id = lattice_ipc_get_string(params, "account");

	(void)link;
	if (strcmp(event, "accounts.changed") == 0)
		take_accounts(self, params);
	else if (strcmp(event, "accounts.loaded") == 0)
	{
		take_accounts(self, params);
		finish_loading(self, lattice_ipc_get_string(params, "error"));
	}
	else if (strcmp(event, "window.show") == 0)
		g_signal_emit(self, signals[SIGNAL_SHOW_WINDOW], 0, user_id, lattice_ipc_get_string(params, "room"),
		              lattice_ipc_get_string(params, "token"));
	else if (strcmp(event, "lock.verifier") == 0 && self->manager != NULL)
	{
		lattice_account_manager_take_verifier_internal(self->manager, lattice_ipc_get_string(params, "verifier"),
		                                               self->answered);
		self->answered = FALSE;
	}
	else if (strcmp(event, "plugins.show") == 0)
	{
		g_autoptr(LatticeApp) app = g_weak_ref_get(&self->app);

		/* a plugin's timer that ran in the daemon */
		if (app != NULL && lattice_ipc_get_string(params, "id") != NULL)
			lattice_app_plugin_show_internal(app, lattice_ipc_get_string(params, "id"),
			                                 lattice_ipc_get_string(params, "title"),
			                                 lattice_ipc_get_string(params, "text"));
	}
	else if (strcmp(event, "qr.state") == 0)
		g_signal_emit(self, signals[SIGNAL_QR_STATE], 0, params);
	else if (strcmp(event, "login.open_uri") == 0)
	{
		const gchar *uri = lattice_ipc_get_string(params, "uri");

		if (self->login != NULL && uri != NULL)
			lattice_account_emit_open_uri_internal(self->login, uri);
	}
	else if (user_id != NULL && self->manager != NULL)
	{
		LatticeAccount *account = lattice_account_manager_lookup(self->manager, user_id);
		LatticeRemoteAccount *remote = account != NULL ? lattice_account_get_remote_internal(account) : NULL;

		if (remote != NULL)
			lattice_remote_account_event(remote, event, params);
	}
}

typedef struct
{
	LatticeDaemonClient *client;   /* ref */
	LatticeIpcCall      *call;
} Asking;

static void
on_passphrase(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Asking *asking = user_data;
	LatticeIpcCall *call = asking->call;
	g_autoptr(LatticeDaemonClient) self = asking->client;
	GError *error = NULL;
	gchar *passphrase = lattice_secret_prompt_ask_passphrase_finish(LATTICE_SECRET_PROMPT(source), result, &error);
	JsonObject *object;

	g_free(asking);
	if (passphrase == NULL)
	{
		lattice_ipc_call_fail(call, error != NULL ? error : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED,
		                                                                       "Cancelled"));
		return;
	}
	object = json_object_new();
	self->answered = TRUE;
	lattice_ipc_set_string(object, "passphrase", passphrase);
	lattice_secret_free(passphrase);
	lattice_ipc_call_return(call, object);
}

static gboolean
on_call(
	LatticeIpcLink *link,
	gpointer        call,
	gpointer        user_data
){
	LatticeDaemonClient *self = user_data;
	LatticeSecretPrompt *prompt;
	JsonObject *params;
	Asking *asking;

	(void)link;
	if (strcmp(lattice_ipc_call_get_method(call), "call.frame") == 0)
	{
		LatticeAccount *account;

		params = lattice_ipc_call_get_params(call);
		account = self->manager != NULL && lattice_ipc_get_string(params, "account") != NULL
		          ? lattice_account_manager_lookup(self->manager, lattice_ipc_get_string(params, "account")) : NULL;
		if (account != NULL && lattice_account_get_remote_internal(account) != NULL)
			lattice_remote_account_take_frame(lattice_account_get_remote_internal(account), params);
		/* looked at: the next one may come */
		lattice_ipc_call_return(call, NULL);
		return TRUE;
	}
	if (strcmp(lattice_ipc_call_get_method(call), "passphrase.ask") != 0)
		return FALSE;
	prompt = self->manager != NULL ? lattice_account_manager_get_secret_prompt_internal(self->manager) : NULL;
	if (prompt == NULL)
		return FALSE;
	params = lattice_ipc_call_get_params(call);
	asking = g_new0(Asking, 1);
	asking->client = g_object_ref(self);
	asking->call = call;
	lattice_secret_prompt_ask_passphrase_async(prompt, lattice_ipc_get_string(params, "title"),
	                                           lattice_ipc_get_string(params, "detail"),
	                                           lattice_ipc_get_bool(params, "create"),
	                                           lattice_ipc_call_get_cancellable(call), on_passphrase, asking);
	return TRUE;
}

/* ── the connection ──────────────────────────────────────────────────── */

static gboolean on_reconnect(gpointer user_data);

static void
on_closed(
	LatticeIpcLink *link,
	gpointer        user_data
){
	g_autoptr(LatticeDaemonClient) self = g_object_ref(LATTICE_DAEMON_CLIENT(user_data));
	GListModel *accounts;
	guint i;

	(void)link;
	drop_link(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CONNECTED]);
	if (self->manager == NULL)
		return;
	accounts = lattice_account_manager_get_accounts(self->manager);
	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);

		lattice_account_set_unreachable_internal(account, "The lattice daemon is not running");
	}
	finish_loading(self, "the lattice daemon went away");
	if (self->reconnect_id == 0)
		self->reconnect_id = g_timeout_add_seconds(RECONNECT_S, on_reconnect, self);
}

static void
on_hello(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeDaemonClient) self = user_data;
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *accounts;
	guint i;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
	{
		finish_loading(self, error->message);
		return;
	}
	self->greeted = TRUE;
	if (self->manager != NULL)
		lattice_account_manager_take_verifier_internal(self->manager, lattice_ipc_get_string(reply, "verifier"), FALSE);
	take_accounts(self, reply);
	/* after a reconnect: what was open is open again */
	accounts = self->manager != NULL ? lattice_account_manager_get_accounts(self->manager) : NULL;
	for (i = 0; accounts != NULL && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		LatticeRemoteAccount *remote = lattice_account_get_remote_internal(account);

		if (remote != NULL)
			lattice_remote_account_reopen(remote);
	}
	tell_state(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CONNECTED]);
	if (lattice_ipc_get_bool(reply, "loaded"))
		finish_loading(self, lattice_ipc_get_string(reply, "error"));
}

static void
say_hello(
	LatticeDaemonClient *self
){
	JsonObject *params = json_object_new();

	json_object_set_int_member(params, "protocol", LATTICE_IPC_VERSION);
	lattice_ipc_set_string(params, "name", self->name);
	json_object_set_boolean_member(params, "window", self->window);
	/* the smart folders, plugins and games here are our own */
	json_object_set_boolean_member(params, "library", TRUE);
	lattice_daemon_client_request_internal(self, NULL, "hello", params, self->cancellable, on_hello,
	                                       g_object_ref(self));
}

static void
use_link(
	LatticeDaemonClient *self,
	GSocketConnection   *connection
){
	drop_link(self);
	self->link = lattice_ipc_link_new(connection);
	g_signal_connect(self->link, "event", G_CALLBACK(on_event), self);
	g_signal_connect(self->link, "call", G_CALLBACK(on_call), self);
	g_signal_connect(self->link, "closed", G_CALLBACK(on_closed), self);
	lattice_ipc_link_start(self->link);
}

static void
on_reconnected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeDaemonClient) self = user_data;
	g_autoptr(GSocketConnection) connection = NULL;

	connection = g_socket_client_connect_finish(G_SOCKET_CLIENT(source), result, NULL);
	if (g_cancellable_is_cancelled(self->cancellable))
		return;
	if (connection == NULL || !lattice_ipc_link_check_peer(connection, NULL))
	{
		if (self->reconnect_id == 0)
			self->reconnect_id = g_timeout_add_seconds(RECONNECT_S, on_reconnect, self);
		return;
	}
	use_link(self, connection);
	say_hello(self);
}

static gboolean
on_reconnect(
	gpointer user_data
){
	LatticeDaemonClient *self = user_data;
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(self->path);

	self->reconnect_id = 0;
	g_socket_client_connect_async(client, G_SOCKET_CONNECTABLE(address), self->cancellable, on_reconnected,
	                              g_object_ref(self));
	return G_SOURCE_REMOVE;
}

/* The daemon's accounts instead of the stored ones; takes @task. */
void
lattice_daemon_client_load_async_internal(
	LatticeDaemonClient *self,
	GTask               *task
){
	if (self->loading != NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "the accounts are being loaded");
		g_object_unref(task);
		return;
	}
	/* loaded already: this client has them */
	if (self->loaded)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	self->loading = task;
	say_hello(self);
}

/* ── finding or starting the daemon ──────────────────────────────────── */

/* These block, briefly: a program's start, before its main loop. */
static GSocketConnection *
try_connect(
	const gchar  *path,
	GError      **error
){
	g_autoptr(GSocketClient) client = g_socket_client_new();
	g_autoptr(GSocketAddress) address = g_unix_socket_address_new(path);
	g_autoptr(GSocketConnection) connection = NULL;

	connection = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(address), NULL, error);
	if (connection == NULL || !lattice_ipc_link_check_peer(connection, error))
		return NULL;
	return g_steal_pointer(&connection);
}

/* A user who installed the systemd unit wants the daemon to be it: in its
 * own cgroup, with its log in the journal, started again when it crashes. */
static gboolean
start_unit(void)
{
	g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
	g_autoptr(GVariant) reply = NULL;

	if (bus == NULL)
		return FALSE;
	reply = g_dbus_connection_call_sync(bus, "org.freedesktop.systemd1", "/org/freedesktop/systemd1",
	                                    "org.freedesktop.systemd1.Manager", "StartUnit",
	                                    g_variant_new("(ss)", UNIT, "replace"), NULL,
	                                    G_DBUS_CALL_FLAGS_NO_AUTO_START, 2000, NULL, NULL);
	return reply != NULL;
}

/* A session of its own: closing the terminal the client was started in
 * must not end the daemon. */
static void
detach_child(
	gpointer user_data
){
	(void)user_data;
	(void)setsid();
	(void)!chdir("/");
}

static gboolean
start_daemon(
	LatticeAccountManager  *manager,
	const gchar * const    *argv,
	GError                **error
){
	g_autoptr(LatticeInstance) instance = lattice_instance_new(lattice_account_manager_get_data_dir(manager));

	/* the unit runs with the user's own store and configuration */
	if (lattice_instance_is_default_store(instance) && g_getenv("LATTICE_CONFIG") == NULL &&
	    !g_strv_contains(argv, "--config") && start_unit())
		return TRUE;
	return g_spawn_async(NULL, (gchar **)argv, NULL,
	                     G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL | G_SPAWN_SEARCH_PATH, detach_child,
	                     NULL, NULL, error);
}

/* Whether another program has the store and is no daemon. */
static gboolean
store_is_free(
	LatticeAccountManager  *manager,
	GError                **error
){
	g_autoptr(LatticeInstance) instance = lattice_instance_new(lattice_account_manager_get_data_dir(manager));

	/* let go again at once: the daemon takes it */
	return lattice_instance_lock(instance, 0, error);
}

/**
 * lattice_daemon_client_attach:
 * @app: a client core with no accounts loaded yet
 * @name: what this client is called (`gtk4`, `tui`, ...)
 * @flags: how to connect
 * @daemon_argv: (nullable) (array zero-terminated=1): the command that
 *   runs a daemon for @app's account store and configuration, for
 *   %LATTICE_DAEMON_CLIENT_START
 * @error: return location for a #GError
 *
 * Makes @app a client of the daemon of its account store.  Afterwards
 * lattice_account_manager_load_async() lists the daemon's accounts and the
 * store is never opened here.
 *
 * It blocks until the daemon answers, at most
 * %LATTICE_DAEMON_START_TIMEOUT_MS when one has to be started: call it
 * before the main loop runs.
 *
 * Returns: (transfer full) (nullable): the connection, or %NULL with
 *   @error set; %LATTICE_ERROR_CONFLICT when a lattice that is no daemon
 *   has the store, %LATTICE_ERROR_NOT_FOUND when no daemon runs and none
 *   was to be started
 */
LatticeDaemonClient *
lattice_daemon_client_attach(
	LatticeApp                *app,
	const gchar               *name,
	LatticeDaemonClientFlags   flags,
	const gchar * const       *daemon_argv,
	GError                   **error
){
	LatticeDaemonClient *self;

	g_return_val_if_fail(LATTICE_IS_APP(app), NULL);
	self = lattice_daemon_client_attach_accounts(lattice_app_get_accounts(app), name, flags, daemon_argv, error);
	/* nothing was read from the daemon yet: that is for the main loop */
	if (self != NULL)
		g_weak_ref_set(&self->app, app);
	return self;
}

/**
 * lattice_daemon_client_attach_accounts:
 * @manager: an account manager with no accounts loaded yet
 * @name: see lattice_daemon_client_attach()
 * @flags: see lattice_daemon_client_attach()
 * @daemon_argv: (nullable) (array zero-terminated=1): see
 *   lattice_daemon_client_attach()
 * @error: return location for a #GError
 *
 * lattice_daemon_client_attach() for a program that has accounts but no
 * #LatticeApp.
 *
 * Returns: (transfer full): the connection, or %NULL with @error set
 */
LatticeDaemonClient *
lattice_daemon_client_attach_accounts(
	LatticeAccountManager     *manager,
	const gchar               *name,
	LatticeDaemonClientFlags   flags,
	const gchar * const       *daemon_argv,
	GError                   **error
){
	g_autoptr(LatticeDaemonClient) self = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GError) busy = NULL;
	gint64 deadline;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(manager), NULL);
	g_return_val_if_fail(name != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);
	self = g_object_new(LATTICE_TYPE_DAEMON_CLIENT, NULL);
	self->name = g_strdup(name);
	self->window = (flags & LATTICE_DAEMON_CLIENT_WINDOW) != 0;
	self->path = lattice_ipc_socket_path(lattice_account_manager_get_data_dir(manager));
	g_set_weak_pointer(&self->manager, manager);

	connection = try_connect(self->path, NULL);
	if (connection == NULL && ((flags & LATTICE_DAEMON_CLIENT_START) == 0 || daemon_argv == NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no lattice daemon is running");
		return NULL;
	}
	if (connection == NULL)
	{
		/* taken: by a daemon that is starting, or by a lattice without one */
		if (store_is_free(manager, &busy) && !start_daemon(manager, daemon_argv, error))
			return NULL;
		deadline = g_get_monotonic_time() + (gint64)LATTICE_DAEMON_START_TIMEOUT_MS * 1000;
		while (connection == NULL && g_get_monotonic_time() < deadline)
		{
			g_usleep(START_POLL_MS * 1000);
			connection = try_connect(self->path, NULL);
			/* a daemon that starts listens within moments of its lock */
			if (connection == NULL && busy != NULL &&
			    g_get_monotonic_time() > deadline - (gint64)(LATTICE_DAEMON_START_TIMEOUT_MS - 2000) * 1000)
				break;
		}
	}
	if (connection == NULL)
	{
		if (busy != NULL)
			g_propagate_error(error, g_steal_pointer(&busy));
		else
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			                    "the lattice daemon did not start; run \"lattice daemon run\" to see why");
		return NULL;
	}
	use_link(self, connection);
	lattice_account_manager_set_daemon_client_internal(manager, self);
	return g_steal_pointer(&self);
}

/**
 * lattice_daemon_client_call_sync:
 * @data_dir: the account store's directory
 * @method: a `daemon.` method (docs/architecture/daemon.org)
 * @params: (nullable): its parameters, a JSON object as text
 * @error: return location for a #GError
 *
 * Asks a running daemon one thing and waits for the answer: for
 * `lattice daemon status` and the like.
 *
 * Returns: (transfer full) (nullable): the answer, a JSON object as text,
 *   or %NULL with @error set (%LATTICE_ERROR_NOT_FOUND when none runs)
 */
gchar *
lattice_daemon_client_call_sync(
	const gchar  *data_dir,
	const gchar  *method,
	const gchar  *params,
	GError      **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *answer = NULL;
	g_autoptr(GSocketConnection) connection = NULL;
	g_autoptr(GDataInputStream) in = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;
	JsonObject *result;
	JsonNode *node;

	g_return_val_if_fail(data_dir != NULL, NULL);
	g_return_val_if_fail(method != NULL, NULL);
	path = lattice_ipc_socket_path(data_dir);
	connection = try_connect(path, NULL);
	if (connection == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no lattice daemon is running");
		return NULL;
	}
	g_socket_set_timeout(g_socket_connection_get_socket(connection), 10);
	line = g_strdup_printf("{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"%s\",\"params\":%s}\n", method,
	                       params != NULL ? params : "{}");
	if (!g_output_stream_write_all(g_io_stream_get_output_stream(G_IO_STREAM(connection)), line, strlen(line), NULL,
	                               NULL, error))
		return NULL;
	in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(connection)));
	answer = g_data_input_stream_read_line_utf8(in, NULL, NULL, error);
	if (answer == NULL)
	{
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon gave no answer");
		return NULL;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, answer, -1, error))
		return NULL;
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon gave no answer");
		return NULL;
	}
	result = lattice_ipc_get_object(json_node_get_object(root), "error");
	if (result != NULL)
	{
		const gchar *text = lattice_ipc_get_string(result, "message");

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", text != NULL ? text : "refused");
		return NULL;
	}
	node = json_object_get_member(json_node_get_object(root), "result");
	return node != NULL ? json_to_string(node, FALSE) : g_strdup("{}");
}

/* The running daemon's id (another after every start), or NULL. */
static gchar *
running_id(
	const gchar *data_dir
){
	g_autofree gchar *answer = lattice_daemon_client_call_sync(data_dir, "daemon.status", NULL, NULL);
	g_autoptr(JsonParser) parser = json_parser_new();

	if (answer == NULL || !json_parser_load_from_data(parser, answer, -1, NULL) ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return NULL;
	return g_strdup(lattice_ipc_get_string(json_node_get_object(json_parser_get_root(parser)), "id"));
}

/**
 * lattice_daemon_client_stop_sync:
 * @data_dir: the account store's directory
 * @restart: start it again
 * @error: return location for a #GError
 *
 * Stops the running daemon and waits until it is gone, or until a new one
 * answers with @restart.
 *
 * Returns: %TRUE once that is so
 */
gboolean
lattice_daemon_client_stop_sync(
	const gchar  *data_dir,
	gboolean      restart,
	GError      **error
){
	g_autofree gchar *answer = NULL;
	g_autofree gchar *before = NULL;
	gint64 deadline;

	g_return_val_if_fail(data_dir != NULL, FALSE);
	before = running_id(data_dir);
	answer = lattice_daemon_client_call_sync(data_dir, "daemon.stop", restart ? "{\"restart\":true}" : NULL, error);
	if (answer == NULL)
		return FALSE;
	deadline = g_get_monotonic_time() + (gint64)LATTICE_DAEMON_START_TIMEOUT_MS * 1000;
	while (g_get_monotonic_time() < deadline)
	{
		g_autofree gchar *now = running_id(data_dir);

		if (restart ? now != NULL && g_strcmp0(now, before) != 0 : now == NULL)
			return TRUE;
		g_usleep(START_POLL_MS * 1000);
	}
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
	                    restart ? "the lattice daemon did not come back; run \"lattice daemon run\" to see why"
	                            : "the lattice daemon is still stopping");
	return FALSE;
}

/**
 * lattice_daemon_client_describe_status:
 * @status: what `daemon.status` answered
 *
 * Returns: (transfer full): the same for a person to read, some lines of
 *   text
 */
gchar *
lattice_daemon_client_describe_status(
	const gchar *status
){
	g_autoptr(JsonParser) parser = json_parser_new();
	GString *text = g_string_new(NULL);
	g_auto(GStrv) clients = NULL;
	g_autofree gchar *names = NULL;
	JsonObject *object;
	JsonArray *accounts;
	guint i;

	g_return_val_if_fail(status != NULL, NULL);
	if (!json_parser_load_from_data(parser, status, -1, NULL) || !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return g_string_free(text, FALSE);
	object = json_node_get_object(json_parser_get_root(parser));
	g_string_append_printf(text, "running: lattice %s, process %" G_GINT64_FORMAT ", for %" G_GINT64_FORMAT " s\n",
	                       lattice_ipc_get_string(object, "version"), lattice_ipc_get_int(object, "pid", 0),
	                       lattice_ipc_get_int(object, "uptime_s", 0));
	accounts = lattice_ipc_get_array(object, "accounts");
	for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++)
	{
		JsonNode *node = json_array_get_element(accounts, i);
		JsonObject *account = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *problem = lattice_ipc_get_string(account, "error");

		g_string_append_printf(text, "account: %s, %s%s%s\n", lattice_ipc_get_string(account, "user_id"),
		                       lattice_ipc_get_string(account, "sync_state"), problem != NULL ? ": " : "",
		                       problem != NULL ? problem : "");
	}
	clients = lattice_ipc_get_strv(object, "clients");
	names = clients != NULL && clients[0] != NULL ? g_strjoinv(", ", clients) : g_strdup("none");
	g_string_append_printf(text, "clients: %s\n", names);
	return g_string_free(text, FALSE);
}
