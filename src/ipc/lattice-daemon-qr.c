/* lattice-daemon-qr.c - signing in with a QR code, for the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An attempt (LatticeQrLogin) belongs to the client that started it: only
 * it is told how it goes (qr.state), and when it goes the attempt is
 * cancelled.  The code itself, which holds a one-time key, crosses to that
 * client to be shown, or from it when it scanned one.
 */

#include "lattice.h"
#include "ipc/lattice-daemon-private.h"

#include <string.h>

/* attempts one client may have at once */
#define MAX_ATTEMPTS (4)

typedef struct
{
	LatticeQrLogin *login;   /* ref */
	LatticeIpcLink *link;    /* ref: the client's */
	gchar          *id;
	guint           idle;
} Attempt;

void
lattice_daemon_qr_free(
	gpointer data
){
	Attempt *a = data;

	g_clear_handle_id(&a->idle, g_source_remove);
	g_signal_handlers_disconnect_by_data(a->login, a);
	lattice_qr_login_cancel(a->login);
	g_object_unref(a->login);
	g_object_unref(a->link);
	g_free(a->id);
	g_free(a);
}

static void
send_state(
	Attempt *a
){
	JsonObject *params = json_object_new();
	guint width = 0;
	g_autoptr(GBytes) modules = lattice_qr_login_get_qr_modules(a->login, &width);

	g_clear_handle_id(&a->idle, g_source_remove);
	lattice_ipc_set_string(params, "id", a->id);
	lattice_ipc_set_enum(params, "state", LATTICE_TYPE_QR_LOGIN_STATE, (gint)lattice_qr_login_get_state(a->login));
	lattice_ipc_set_string(params, "status", lattice_qr_login_get_status_text(a->login));
	json_object_set_int_member(params, "check_code", lattice_qr_login_get_check_code(a->login));
	lattice_ipc_set_string(params, "user_code", lattice_qr_login_get_user_code(a->login));
	lattice_ipc_set_string(params, "uri", lattice_qr_login_get_verification_uri(a->login));
	if (modules != NULL)
	{
		gsize length;
		const guchar *data = g_bytes_get_data(modules, &length);
		gchar *text = g_base64_encode(data, length);

		lattice_ipc_set_string(params, "modules", text);
		json_object_set_int_member(params, "width", width);
		lattice_secret_free(text);
	}
	lattice_ipc_link_notify(a->link, "qr.state", params);
}

static gboolean
on_idle(
	gpointer user_data
){
	Attempt *a = user_data;

	a->idle = 0;
	send_state(a);
	return G_SOURCE_REMOVE;
}

static void
on_notify(
	GObject    *login,
	GParamSpec *pspec,
	gpointer    user_data
){
	Attempt *a = user_data;

	(void)login;
	(void)pspec;
	if (a->idle == 0)
		a->idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, on_idle, a, NULL);
}

/* An attempt under way: its client's table may be gone when it ends. */
typedef struct
{
	LatticeIpcCall *call;
	GHashTable     *attempts;   /* ref */
	gchar          *id;
} Running;

static void
on_finished(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Running *run = user_data;
	Attempt *a = g_hash_table_lookup(run->attempts, run->id);
	LatticeQrLogin *login = LATTICE_QR_LOGIN(source);
	GError *error = NULL;

	if (a != NULL && a->login == login)
		send_state(a);
	if (lattice_qr_login_finish(login, result, &error))
	{
		JsonObject *object = json_object_new();

		if (lattice_qr_login_get_account(login) != NULL)
			lattice_ipc_set_string(object, "user_id", lattice_account_get_user_id(lattice_qr_login_get_account(login)));
		lattice_ipc_call_return(run->call, object);
	}
	else
		lattice_ipc_call_fail(run->call, error);
	g_hash_table_remove(run->attempts, run->id);
	g_hash_table_unref(run->attempts);
	g_free(run->id);
	g_free(run);
}

/* Starts @login (taken) for @peer's link. */
static void
start(
	GHashTable     *attempts,
	LatticeIpcLink *link,
	LatticeIpcCall *call,
	LatticeQrLogin *login
){
	JsonObject *params = lattice_ipc_call_get_params(call);
	const gchar *text = lattice_ipc_get_string(params, "scanned");
	g_autoptr(GBytes) scanned = NULL;
	Attempt *a = g_new0(Attempt, 1);
	Running *run = g_new0(Running, 1);

	if (text != NULL)
	{
		gsize length = 0;
		guchar *data = g_base64_decode(text, &length);

		scanned = g_bytes_new_take(data, length);
	}
	a->login = login;
	a->link = g_object_ref(link);
	a->id = g_strdup(lattice_ipc_get_string(params, "id"));
	g_signal_connect(login, "notify", G_CALLBACK(on_notify), a);
	g_hash_table_replace(attempts, a->id, a);
	run->call = call;
	run->attempts = g_hash_table_ref(attempts);
	run->id = g_strdup(a->id);
	lattice_qr_login_start_async(login, scanned, NULL, on_finished, run);
}

/* A sign-in that waits for the secret store. */
typedef struct
{
	LatticeIpcCall *call;
	LatticeIpcLink *link;       /* ref */
	GHashTable     *attempts;   /* ref */
} Waiting;

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Waiting *w = user_data;
	LatticeAccountManager *manager = LATTICE_ACCOUNT_MANAGER(source);
	LatticeQrLogin *login = NULL;
	GError *error = NULL;

	if (lattice_account_manager_unlock_finish(manager, result, &error))
		login = lattice_qr_login_new_sign_in(manager, lattice_ipc_get_string(lattice_ipc_call_get_params(w->call),
		                                                                     "homeserver"), &error);
	if (login != NULL)
		start(w->attempts, w->link, w->call, login);
	else
		lattice_ipc_call_fail(w->call, error);
	g_hash_table_unref(w->attempts);
	g_object_unref(w->link);
	g_free(w);
}

void
lattice_daemon_qr_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *method = lattice_ipc_call_get_method(call);
	const gchar *id = lattice_ipc_get_string(params, "id");
	Attempt *a = id != NULL ? g_hash_table_lookup(peer->attempts, id) : NULL;
	GError *error = NULL;

	(void)watch;
	if (peer->locked && strcmp(method, "qr.cancel") != 0)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice is locked");
	else if (strcmp(method, "qr.start") == 0)
	{
		if (id == NULL || strlen(id) > 64 || a != NULL || g_hash_table_size(peer->attempts) >= MAX_ATTEMPTS)
			error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "an attempt needs an id of its own");
		else if (lattice_ipc_get_bool(params, "new_device"))
		{
			Waiting *w = g_new0(Waiting, 1);

			w->call = call;
			w->link = g_object_ref(peer->link);
			w->attempts = g_hash_table_ref(peer->attempts);
			lattice_account_manager_unlock_async(lattice_app_get_accounts(lattice_daemon_get_app_internal(peer->daemon)),
			                                     lattice_ipc_call_get_cancellable(call), on_unlocked, w);
			return;
		}
		else
		{
			LatticeWatch *whose = lattice_daemon_find_watch_internal(peer->daemon, params, &error);
			LatticeQrLogin *login = whose != NULL ? lattice_qr_login_new_link(lattice_watch_get_account(whose), &error)
			                                      : NULL;

			if (login != NULL)
			{
				start(peer->attempts, peer->link, call, login);
				return;
			}
		}
	}
	else if (a == NULL)
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "this attempt is over");
	else if (strcmp(method, "qr.confirm") == 0)
		(void)lattice_qr_login_confirm_check_code(a->login, (guint)CLAMP(lattice_ipc_get_int(params, "code", 0), 0, 9999),
		                                          &error);
	else if (strcmp(method, "qr.cancel") == 0)
		lattice_qr_login_cancel(a->login);
	else
		error = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "no such method");
	if (error != NULL)
		lattice_ipc_call_fail(call, error);
	else
		lattice_ipc_call_return(call, NULL);
}
