/* lattice-remote-secrets.c - plugins' and AI providers' keys, in a client
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * With `security.secret_backend: passphrase` only the daemon has the
 * secret store open.  This is a MatrixSecretStore that asks it, for the
 * two kinds of secrets a client itself uses: plugins' settings
 * (lattice-plugins) and AI providers' keys (lattice-ai).  The daemon
 * answers for nothing else: sessions, room keys and recovery secrets
 * cannot be asked for.  With the keyring a client opens it itself.
 */

#include "lattice.h"
#include "ipc/lattice-remote-private.h"
#include "matrix-glib.h"

#include <string.h>

#define LATTICE_TYPE_REMOTE_SECRETS (lattice_remote_secrets_get_type ())
G_DECLARE_FINAL_TYPE(LatticeRemoteSecrets, lattice_remote_secrets, LATTICE, REMOTE_SECRETS, GObject)

struct _LatticeRemoteSecrets
{
	GObject              parent_instance;
	LatticeDaemonClient *client;   /* weak: it outlives the accounts that have us */
};

static void lattice_remote_secrets_iface_init(MatrixSecretStoreInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeRemoteSecrets, lattice_remote_secrets, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(MATRIX_TYPE_SECRET_STORE, lattice_remote_secrets_iface_init))

static void
lattice_remote_secrets_dispose(
	GObject *object
){
	g_clear_weak_pointer(&LATTICE_REMOTE_SECRETS(object)->client);
	G_OBJECT_CLASS(lattice_remote_secrets_parent_class)->dispose(object);
}

static void
lattice_remote_secrets_class_init(
	LatticeRemoteSecretsClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_remote_secrets_dispose;
}

static void
lattice_remote_secrets_init(
	LatticeRemoteSecrets *self
){
	(void)self;
}

GObject *
lattice_remote_secrets_new_internal(
	LatticeDaemonClient *client
){
	LatticeRemoteSecrets *self = g_object_new(LATTICE_TYPE_REMOTE_SECRETS, NULL);

	g_set_weak_pointer(&self->client, client);
	return G_OBJECT(self);
}

static void
on_answer(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) reply = NULL;
	GError *error = NULL;
	const gchar *value;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	value = reply != NULL ? lattice_ipc_get_string(reply, "value") : NULL;
	if (reply == NULL)
		g_task_return_error(task, error);
	else if (value != NULL)
	{
		gsize length = 0;
		guchar *data = g_base64_decode(value, &length);

		g_task_return_pointer(task, matrix_secure_bytes_new(data, length), (GDestroyNotify)g_bytes_unref);
		matrix_secure_wipe(data, length);
		g_free(data);
		matrix_secure_wipe((gpointer)value, strlen(value));
	}
	else
		/* no such secret, or stored */
		g_task_return_pointer(task, NULL, NULL);
}

static void
ask(
	MatrixSecretStore   *store,
	const gchar         *method,
	const gchar         *account,
	const gchar         *name,
	GBytes              *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeRemoteSecrets *self = LATTICE_REMOTE_SECRETS(store);
	GTask *task = g_task_new(self, cancellable, callback, user_data);
	JsonObject *params;

	if (self->client == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the lattice daemon is not running");
		g_object_unref(task);
		return;
	}
	params = json_object_new();
	lattice_ipc_set_string(params, "owner", account);
	lattice_ipc_set_string(params, "name", name);
	if (value != NULL)
	{
		gsize length;
		const guchar *data = g_bytes_get_data(value, &length);
		gchar *text = g_base64_encode(data != NULL ? data : (const guchar *)"", length);

		lattice_ipc_set_string(params, "value", text);
		matrix_secure_free_string(text);
	}
	lattice_daemon_client_request_internal(self->client, NULL, method, params, cancellable, on_answer, task);
}

static void
store_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GBytes              *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ask(store, "secrets.store", account, name, value, cancellable, callback, user_data);
}

static void
lookup_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ask(store, "secrets.lookup", account, name, NULL, cancellable, callback, user_data);
}

static void
clear_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ask(store, "secrets.clear", account, name, NULL, cancellable, callback, user_data);
}

static gboolean
done_finish(
	MatrixSecretStore  *store,
	GAsyncResult       *result,
	GError            **error
){
	GError *local = NULL;

	(void)store;
	(void)g_task_propagate_pointer(G_TASK(result), &local);
	if (local == NULL)
		return TRUE;
	g_propagate_error(error, local);
	return FALSE;
}

static GBytes *
lookup_finish(
	MatrixSecretStore  *store,
	GAsyncResult       *result,
	GError            **error
){
	(void)store;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_remote_secrets_iface_init(
	MatrixSecretStoreInterface *iface
){
	iface->store_async = store_async;
	iface->store_finish = done_finish;
	iface->lookup_async = lookup_async;
	iface->lookup_finish = lookup_finish;
	iface->clear_async = clear_async;
	iface->clear_finish = done_finish;
}
