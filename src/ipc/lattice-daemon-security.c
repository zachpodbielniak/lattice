/* lattice-daemon-security.c - an account's encryption settings, for the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The encryption engine is the daemon's.  A client's LatticeSecurityCenter
 * mirrors what this file sends (a state, the sessions of the users it
 * asked about, every verification under way) and asks for the rest by
 * `security.*` methods; each of them calls the daemon's own center, where
 * every check is made.
 *
 * A verification has an id both sides know it by: the client that starts
 * one chooses it, so that it has something to show at once.
 *
 * Two secrets cross here, once each and only between the daemon and the
 * client the user is at: the recovery key or passphrase the user typed,
 * and the recovery key that was just made.  Neither is ever broadcast.
 * A verification's own short-lived values (emoji, QR payload) go to every
 * client, since any of them may be the one that shows it.
 */

#include "lattice.h"
#include "ipc/lattice-daemon-private.h"
#include "security/lattice-security-private.h"

#include <string.h>

/* A verification the clients were told of. */
typedef struct
{
	LatticeSecurityWatch       *watch;     /* borrowed */
	LatticeVerificationSession *session;   /* ref */
	gchar                      *id;
} Verification;

struct _LatticeSecurityWatch
{
	LatticeDaemon         *daemon;    /* borrowed */
	LatticeAccount        *account;   /* borrowed: the watch that has us holds it */
	LatticeSecurityCenter *center;    /* ref */
	GHashTable            *devices;   /* user id -> GListModel: users asked about */
	GHashTable            *sessions;  /* id -> Verification */
	gchar                 *next_id;   /* the id the next verification gets, or NULL */
	guint                  serial;
};

static JsonObject *
params_new(
	LatticeSecurityWatch *self
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "account", lattice_account_get_user_id(self->account));
	return params;
}

/* ── the state ───────────────────────────────────────────────────────── */

JsonObject *
lattice_security_describe_internal(
	LatticeSecurityCenter *center
){
	JsonObject *object = json_object_new();
	guint total;
	guint imported;
	guint failed;
	gdouble fraction = lattice_security_center_get_restore_progress(center, &total, &imported, &failed);

	lattice_ipc_set_string(object, "user_id", lattice_security_center_get_user_id(center));
	lattice_ipc_set_string(object, "device_id", lattice_security_center_get_device_id(center));
	lattice_ipc_set_string(object, "fingerprint", lattice_security_center_get_fingerprint(center));
	lattice_ipc_set_enum(object, "crypto", LATTICE_TYPE_CRYPTO_STATE,
	                     (gint)lattice_security_center_get_crypto_state(center));
	lattice_ipc_set_string(object, "crypto_error", lattice_security_center_get_crypto_error(center));
	lattice_ipc_set_enum(object, "cross_signing", LATTICE_TYPE_CROSS_SIGNING_STATE,
	                     (gint)lattice_security_center_get_cross_signing(center));
	json_object_set_boolean_member(object, "unsigned", lattice_security_center_is_unsigned(center));
	json_object_set_boolean_member(object, "has_keys", lattice_security_center_get_has_cross_signing_keys(center));
	json_object_set_boolean_member(object, "secret_storage", lattice_security_center_get_has_secret_storage(center));
	lattice_ipc_set_enum(object, "key_backup", LATTICE_TYPE_KEY_BACKUP_STATE,
	                     (gint)lattice_security_center_get_key_backup(center));
	lattice_ipc_set_string(object, "key_backup_version", lattice_security_center_get_key_backup_version(center));
	lattice_ipc_set_enum(object, "backup_key", LATTICE_TYPE_BACKUP_KEY_STORAGE,
	                     (gint)lattice_security_center_get_backup_key_storage(center));
	lattice_ipc_set_string(object, "recovery_warning", lattice_security_center_get_recovery_warning(center));
	json_object_set_boolean_member(object, "busy", lattice_security_center_get_busy(center));
	lattice_ipc_set_string(object, "status", lattice_security_center_get_status_text(center));
	json_object_set_int_member(object, "restored", lattice_security_center_get_restored_keys(center));
	json_object_set_boolean_member(object, "restoring", lattice_security_center_is_restoring(center));
	json_object_set_double_member(object, "restore_progress", fraction);
	json_object_set_int_member(object, "restore_total", total);
	json_object_set_int_member(object, "restore_imported", imported);
	json_object_set_int_member(object, "restore_failed", failed);
	lattice_ipc_set_enum(object, "dehydrated", LATTICE_TYPE_DEHYDRATED_STATE,
	                     (gint)lattice_security_center_get_dehydrated_state(center));
	json_object_set_int_member(object, "rehydrated", lattice_security_center_get_rehydrated_keys(center));
	return object;
}

/* ── the sessions (devices) of a user ────────────────────────────────── */

static JsonObject *
describe_devices(
	LatticeSecurityWatch *self,
	const gchar          *user_id
){
	JsonObject *params = params_new(self);
	JsonArray *list = json_array_new();
	GListModel *devices = lattice_security_center_get_devices(self->center, user_id);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, i);
		JsonObject *o = json_object_new();

		lattice_ipc_set_string(o, "device_id", lattice_device_get_device_id(device));
		lattice_ipc_set_string(o, "name", lattice_device_get_display_name(device));
		lattice_ipc_set_string(o, "fingerprint", lattice_device_get_fingerprint(device));
		json_object_set_int_member(o, "last_seen", lattice_device_get_last_seen(device));
		json_object_set_boolean_member(o, "verified", lattice_device_get_verified(device));
		json_object_set_boolean_member(o, "locally_verified", lattice_device_get_locally_verified(device));
		json_object_set_boolean_member(o, "blocked", lattice_device_get_blocked(device));
		json_object_set_boolean_member(o, "current", lattice_device_get_is_current(device));
		json_array_add_object_element(list, o);
	}
	lattice_ipc_set_string(params, "user_id", user_id);
	json_object_set_array_member(params, "devices", list);
	lattice_ipc_set_enum(params, "trust", LATTICE_TYPE_TRUST_LEVEL,
	                     (gint)lattice_security_center_get_user_trust(self->center, user_id));
	return params;
}

static void
send_devices(
	LatticeSecurityWatch *self,
	const gchar          *user_id
){
	lattice_daemon_broadcast_internal(self->daemon, "security.devices", describe_devices(self, user_id));
}

static void
on_devices_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeSecurityWatch *self = user_data;
	GHashTableIter it;
	gpointer key;
	gpointer value;

	(void)position;
	(void)removed;
	(void)added;
	g_hash_table_iter_init(&it, self->devices);
	while (g_hash_table_iter_next(&it, &key, &value))
		if (value == (gpointer)model)
		{
			send_devices(self, key);
			return;
		}
}

static void
on_devices_changed(
	LatticeSecurityCenter *center,
	const gchar           *user_id,
	gpointer               user_data
){
	LatticeSecurityWatch *self = user_data;

	(void)center;
	/* the list may be the same and the trust another */
	if (user_id != NULL && g_hash_table_contains(self->devices, user_id))
		send_devices(self, user_id);
}

static void
on_identity_changed(
	LatticeSecurityCenter *center,
	const gchar           *user_id,
	gboolean               was_verified,
	gpointer               user_data
){
	LatticeSecurityWatch *self = user_data;
	JsonObject *params = params_new(self);

	(void)center;
	lattice_ipc_set_string(params, "user_id", user_id);
	json_object_set_boolean_member(params, "was_verified", was_verified);
	lattice_daemon_broadcast_internal(self->daemon, "security.identity_changed", params);
}

static void
on_lookup_changed(
	LatticeSecurityCenter *center,
	const gchar           *room_id,
	const gchar           *session_id,
	gpointer               user_data
){
	LatticeSecurityWatch *self = user_data;
	JsonObject *params = params_new(self);

	(void)center;
	lattice_ipc_set_string(params, "room", room_id);
	lattice_ipc_set_string(params, "session_id", session_id);
	lattice_daemon_broadcast_internal(self->daemon, "security.lookup_changed", params);
}

/* ── verifications ───────────────────────────────────────────────────── */

static JsonObject *
describe_verification(
	Verification *v
){
	JsonObject *object = lattice_verification_session_to_json_internal(v->session);

	lattice_ipc_set_string(object, "id", v->id);
	return object;
}

static void
send_verification(
	Verification *v
){
	JsonObject *params = params_new(v->watch);

	json_object_set_object_member(params, "session", describe_verification(v));
	lattice_daemon_broadcast_internal(v->watch->daemon, "security.session", params);
}

static void
on_verification_state(
	GObject    *session,
	GParamSpec *pspec,
	gpointer    user_data
){
	Verification *v = user_data;

	(void)pspec;
	send_verification(v);
	/* over: this was the last the clients hear of it */
	if (lattice_verification_session_is_finished(LATTICE_VERIFICATION_SESSION(session)))
		g_hash_table_remove(v->watch->sessions, v->id);
}

static void
verification_free(
	gpointer data
){
	Verification *v = data;

	g_signal_handlers_disconnect_by_data(v->session, v);
	g_object_unref(v->session);
	g_free(v->id);
	g_free(v);
}

/* No longer listed, and not because it ended (on_verification_state()). */
static gboolean
is_dropped(
	gpointer key,
	gpointer value,
	gpointer user_data
){
	Verification *v = value;

	(void)key;
	return !lattice_verification_session_is_finished(v->session) &&
	       !g_list_store_find(G_LIST_STORE(user_data), v->session, NULL);
}

static void
on_sessions_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeSecurityWatch *self = user_data;
	guint i;

	/* signed out: what was under way went without a last word */
	if (removed > 0)
		g_hash_table_foreach_remove(self->sessions, is_dropped, model);
	for (i = 0; i < added; i++)
	{
		Verification *v = g_new0(Verification, 1);

		v->watch = self;
		v->session = g_list_model_get_item(model, position + i);
		v->id = self->next_id != NULL ? g_steal_pointer(&self->next_id) : g_strdup_printf("d%u", ++self->serial);
		g_hash_table_replace(self->sessions, v->id, v);
		g_signal_connect(v->session, "notify::state", G_CALLBACK(on_verification_state), v);
		send_verification(v);
	}
}

JsonArray *
lattice_security_watch_describe_sessions(
	LatticeSecurityWatch *self
){
	JsonArray *list = json_array_new();
	GHashTableIter it;
	gpointer value;

	g_hash_table_iter_init(&it, self->sessions);
	while (g_hash_table_iter_next(&it, NULL, &value))
		json_array_add_object_element(list, describe_verification(value));
	return list;
}

/* ── the watch ───────────────────────────────────────────────────────── */

LatticeSecurityWatch *
lattice_security_watch_new(
	LatticeDaemon  *daemon,
	LatticeAccount *account,
	GCallback       on_notify,
	gpointer        user_data
){
	LatticeSecurityWatch *self = g_new0(LatticeSecurityWatch, 1);
	GListModel *sessions;

	self->daemon = daemon;
	self->account = account;
	self->center = g_object_ref(lattice_account_get_security(account));
	self->devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->sessions = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, verification_free);
	g_signal_connect(self->center, "notify", on_notify, user_data);
	g_signal_connect(self->center, "devices-changed", G_CALLBACK(on_devices_changed), self);
	g_signal_connect(self->center, "identity-changed", G_CALLBACK(on_identity_changed), self);
	g_signal_connect(self->center, "backup-lookup-changed", G_CALLBACK(on_lookup_changed), self);
	sessions = lattice_security_center_get_sessions(self->center);
	g_signal_connect(sessions, "items-changed", G_CALLBACK(on_sessions_items), self);
	on_sessions_items(sessions, 0, 0, g_list_model_get_n_items(sessions), self);
	return self;
}

void
lattice_security_watch_free(
	LatticeSecurityWatch *self,
	gpointer              user_data
){
	GHashTableIter it;
	gpointer value;

	g_signal_handlers_disconnect_by_data(self->center, self);
	g_signal_handlers_disconnect_by_data(self->center, user_data);
	if (lattice_security_center_get_sessions(self->center) != NULL)
		g_signal_handlers_disconnect_by_data(lattice_security_center_get_sessions(self->center), self);
	g_hash_table_iter_init(&it, self->devices);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_signal_handlers_disconnect_by_data(value, self);
	g_hash_table_unref(self->devices);
	g_hash_table_unref(self->sessions);
	g_object_unref(self->center);
	g_free(self->next_id);
	g_free(self);
}

/* ── what a client asks for ──────────────────────────────────────────── */

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeIpcCall *call = user_data;
	GError *error = NULL;

	if (lattice_security_center_finish(LATTICE_SECURITY_CENTER(source), result, &error))
		lattice_ipc_call_return(call, NULL);
	else
		lattice_ipc_call_fail(call, error);
}

static void
on_recovery(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeIpcCall *call = user_data;
	GError *error = NULL;
	gchar *key = lattice_security_center_setup_recovery_finish(LATTICE_SECURITY_CENTER(source), result, &error);
	JsonObject *object;

	if (key == NULL)
	{
		lattice_ipc_call_fail(call, error);
		return;
	}
	/* to the client that asked, once */
	object = json_object_new();
	lattice_ipc_set_string(object, "recovery_key", key);
	lattice_secret_free(key);
	lattice_ipc_call_return(call, object);
}

/* A verification @run started, under the id the client chose. */
static gboolean
start_verification(
	LatticeSecurityWatch  *self,
	JsonObject            *params,
	GError               **error
){
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *user_id = lattice_ipc_get_string(params, "user_id");
	const gchar *device_id = lattice_ipc_get_string(params, "device_id");
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	g_autoptr(LatticeVerificationSession) session = NULL;

	if (user_id == NULL || (device_id == NULL && room_id == NULL) ||
	    (id != NULL && (strlen(id) > 64 || g_hash_table_contains(self->sessions, id))))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "name whom to verify");
		return FALSE;
	}
	g_free(self->next_id);
	self->next_id = g_strdup(id);
	session = device_id != NULL
		? lattice_security_center_verify_device(self->center, user_id, device_id, error)
		: lattice_security_center_verify_user(self->center, room_id, user_id, error);
	g_clear_pointer(&self->next_id, g_free);
	return session != NULL;
}

/* What the user does in the verification dialog. */
static gboolean
act_on_verification(
	LatticeSecurityWatch  *self,
	JsonObject            *params,
	GError               **error
){
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *action = lattice_ipc_get_string(params, "action");
	Verification *v = id != NULL ? g_hash_table_lookup(self->sessions, id) : NULL;
	g_autoptr(LatticeVerificationSession) session = NULL;

	if (v == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "this verification is over");
		return FALSE;
	}
	session = g_object_ref(v->session);
	if (g_strcmp0(action, "accept") == 0)
		return lattice_verification_session_accept(session, error);
	if (g_strcmp0(action, "start_sas") == 0)
		return lattice_verification_session_start_sas(session, error);
	if (g_strcmp0(action, "confirm") == 0)
		return lattice_verification_session_confirm(session, error);
	if (g_strcmp0(action, "confirm_reciprocation") == 0)
		return lattice_verification_session_confirm_reciprocation(session, error);
	if (g_strcmp0(action, "scan_qr") == 0)
	{
		const gchar *text = lattice_ipc_get_string(params, "payload");
		g_autoptr(GBytes) payload = NULL;
		guchar *data;
		gsize length = 0;

		data = g_base64_decode(text != NULL ? text : "", &length);
		payload = g_bytes_new_take(data, length);
		return lattice_verification_session_scan_qr(session, payload, error);
	}
	if (g_strcmp0(action, "mismatch") == 0)
		lattice_verification_session_mismatch(session);
	else if (g_strcmp0(action, "cancel") == 0)
		lattice_verification_session_cancel(session);
	else
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no such step of a verification");
		return FALSE;
	}
	return TRUE;
}

/* @method without its "security."; FALSE when there is no such method. */
gboolean
lattice_security_watch_run(
	LatticeSecurityWatch *self,
	const gchar          *method,
	LatticeIpcCall       *call,
	JsonObject           *params
){
	GCancellable *c = lattice_ipc_call_get_cancellable(call);
	const gchar *user_id = lattice_ipc_get_string(params, "user_id");
	const gchar *device_id = lattice_ipc_get_string(params, "device_id");
	const gchar *secret = lattice_ipc_get_string(params, "secret");
	const gchar *name = lattice_ipc_get_string(params, "name");
	const gchar *text;
	GError *error = NULL;
	gboolean ok;

	if (strcmp(method, "devices") == 0)
	{
		if (user_id == NULL)
		{
			lattice_ipc_call_fail(call, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_INVALID, "whose sessions?"));
			return TRUE;
		}
		if (!g_hash_table_contains(self->devices, user_id))
		{
			GListModel *model = lattice_security_center_get_devices(self->center, user_id);

			g_hash_table_replace(self->devices, g_strdup(user_id), g_object_ref(model));
			g_signal_connect(model, "items-changed", G_CALLBACK(on_devices_items), self);
		}
		lattice_ipc_call_return(call, describe_devices(self, user_id));
		return TRUE;
	}
	if (strcmp(method, "refresh") == 0)
		lattice_security_center_refresh_async(self->center, c, on_done, call);
	else if (strcmp(method, "enable_backup") == 0)
		lattice_security_center_enable_backup_async(self->center, c, on_done, call);
	else if (strcmp(method, "store_backup_key") == 0)
		lattice_security_center_store_backup_key_async(self->center, c, on_done, call);
	else if (strcmp(method, "restore_backup") == 0)
		lattice_security_center_restore_backup_async(self->center, secret, c, on_done, call);
	else if (strcmp(method, "delete_dehydrated") == 0)
		lattice_security_center_delete_dehydrated_async(self->center, lattice_ipc_get_bool(params, "forget_key"), c,
		                                                on_done, call);
	else if (strcmp(method, "setup_recovery") == 0)
		lattice_security_center_setup_recovery_async(self->center, secret, lattice_ipc_get_bool(params, "reset"), c,
		                                             on_recovery, call);
	else if (strcmp(method, "unlock") == 0 && secret != NULL)
		lattice_security_center_unlock_async(self->center, secret, lattice_ipc_get_bool(params, "passphrase"), c,
		                                     on_done, call);
	else if (strcmp(method, "rename_device") == 0 && device_id != NULL && name != NULL)
		lattice_security_center_rename_device_async(self->center, device_id, name, c, on_done, call);
	else if (strcmp(method, "delete_device") == 0 && device_id != NULL)
		lattice_security_center_delete_device_async(self->center, device_id, c, on_done, call);
	else
	{
		if (strcmp(method, "verify") == 0)
			ok = start_verification(self, params, &error);
		else if (strcmp(method, "session") == 0)
			ok = act_on_verification(self, params, &error);
		else if (strcmp(method, "cancel_restore") == 0)
		{
			lattice_security_center_cancel_restore(self->center);
			ok = TRUE;
		}
		else if (strcmp(method, "verify_manually") == 0 && user_id != NULL && device_id != NULL)
		{
			text = lattice_ipc_get_string(params, "fingerprint");
			ok = lattice_security_center_verify_device_manually(self->center, user_id, device_id,
			                                                    text != NULL ? text : "", &error);
		}
		else if (strcmp(method, "block_device") == 0 && user_id != NULL && device_id != NULL)
			ok = lattice_security_center_block_device(self->center, user_id, device_id,
			                                          lattice_ipc_get_bool(params, "blocked"), &error);
		else if (strcmp(method, "acknowledge_identity") == 0 && user_id != NULL)
			ok = lattice_security_center_acknowledge_identity(self->center, user_id, &error);
		else
			return FALSE;
		if (ok)
			lattice_ipc_call_return(call, NULL);
		else
			lattice_ipc_call_fail(call, error);
	}
	return TRUE;
}
