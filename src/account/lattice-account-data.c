/* lattice-account-data.c - what lattice itself stores with an account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * See lattice-account-data-private.h.  In the process that has the
 * account it is the Matrix client's account data and a value of the
 * encrypted store (read and written on lattice's I/O thread with a handle
 * of its own).  In a client of the daemon it is a copy the daemon keeps
 * up to date, and writes go there.
 */

#include "account/lattice-account-data-private.h"
#include "ipc/lattice-remote-private.h"
#include "util/lattice-io.h"

struct _LatticeAccountData
{
	GObject         parent_instance;
	MatrixClient   *client;       /* ref, or NULL in a client of the daemon */
	gulong          changed_id;
	LatticeAccount *account;      /* weak, there */
	GHashTable     *contents;     /* type -> JsonObject, there */
};

G_DEFINE_FINAL_TYPE(LatticeAccountData, lattice_account_data, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	SIGNAL_STORE_CHANGED,
	SIGNAL_INDEXED,
	SIGNAL_SYNCED,
	SIGNAL_FLUSH,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static const gchar *const ours[] = { LATTICE_SMART_FOLDERS_EVENT, LATTICE_DASHBOARD_EVENT, NULL };

gboolean
lattice_account_data_is_ours(
	const gchar *type_or_key
){
	return type_or_key != NULL && (g_strv_contains(ours, type_or_key) || g_str_has_prefix(type_or_key, "lattice.smart_folders.") ||
	                               g_str_has_prefix(type_or_key, "lattice.unsaved."));
}

static void
lattice_account_data_dispose(
	GObject *object
){
	LatticeAccountData *self = LATTICE_ACCOUNT_DATA(object);

	if (self->client != NULL)
		g_clear_signal_handler(&self->changed_id, self->client);
	g_clear_object(&self->client);
	g_clear_weak_pointer(&self->account);
	G_OBJECT_CLASS(lattice_account_data_parent_class)->dispose(object);
}

static void
lattice_account_data_finalize(
	GObject *object
){
	g_hash_table_unref(LATTICE_ACCOUNT_DATA(object)->contents);
	G_OBJECT_CLASS(lattice_account_data_parent_class)->finalize(object);
}

static void
lattice_account_data_class_init(
	LatticeAccountDataClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_account_data_dispose;
	G_OBJECT_CLASS(klass)->finalize = lattice_account_data_finalize;
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_STORE_CHANGED] = g_signal_new("store-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                             NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_INDEXED] = g_signal_new("indexed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
	signals[SIGNAL_FLUSH] = g_signal_new("flush", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                     G_TYPE_NONE, 0);
	signals[SIGNAL_SYNCED] = g_signal_new("synced", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                      NULL, G_TYPE_NONE, 0);
}

static void
lattice_account_data_init(
	LatticeAccountData *self
){
	self->contents = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)json_object_unref);
}

static void
on_client_data(
	MatrixClient *client,
	const gchar  *type,
	gpointer      user_data
){
	(void)client;
	if (type != NULL && g_strv_contains(ours, type))
		g_signal_emit(user_data, signals[SIGNAL_CHANGED], 0, type);
}

LatticeAccountData *
lattice_account_data_new_local(
	MatrixClient *client
){
	LatticeAccountData *self = g_object_new(LATTICE_TYPE_ACCOUNT_DATA, NULL);

	self->client = g_object_ref(client);
	self->changed_id = g_signal_connect(client, "account-data-changed", G_CALLBACK(on_client_data), self);
	return self;
}

LatticeAccountData *
lattice_account_data_new_remote(
	LatticeAccount *account
){
	LatticeAccountData *self = g_object_new(LATTICE_TYPE_ACCOUNT_DATA, NULL);

	g_set_weak_pointer(&self->account, account);
	return self;
}

/* ── the homeserver's part ───────────────────────────────────────────── */

JsonObject *
lattice_account_data_get(
	LatticeAccountData *self,
	const gchar        *type
){
	if (self->client != NULL)
		return matrix_client_get_account_data(self->client, type);
	return g_hash_table_lookup(self->contents, type);
}

static gchar *
to_text(
	JsonObject *object
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);

	json_node_set_object(node, object);
	return json_to_string(node, FALSE);
}

static void
on_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;

	if (matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

void
lattice_account_data_set_async(
	LatticeAccountData  *self,
	const gchar         *type,
	JsonObject          *content,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	if (self->client == NULL)
	{
		g_autofree gchar *text = to_text(content);

		if (lattice_remote_ask_internal(self->account, self, lattice_account_data_set_async, NULL, NULL, cancellable,
		                                callback, user_data, "account.data_set", "type", 's', type, "content", 's', text,
		                                NULL))
			return;
	}
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_data_set_async);
	if (self->client != NULL)
	{
		matrix_client_set_account_data_async(self->client, type, content, cancellable, on_set, task);
		return;
	}
	g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
	g_object_unref(task);
}

gboolean
lattice_account_data_finish(
	LatticeAccountData  *self,
	GAsyncResult        *result,
	GError             **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── this computer's part ────────────────────────────────────────────── */

typedef struct
{
	MatrixStore *store;
	gchar       *key;
	gchar       *value;    /* to write; NULL to read */
} StoreJob;

static void
store_job_free(
	gpointer data
){
	StoreJob *job = data;

	g_clear_object(&job->store);
	g_free(job->key);
	g_free(job->value);
	g_free(job);
}

/* On lattice's I/O thread: a handle of our own on the account's store. */
static void
store_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	StoreJob *job = task_data;
	g_autoptr(MatrixStore) handle = matrix_store_open_thread_handle(job->store, NULL);
	GError *error = NULL;
	gchar *value;

	(void)source;
	(void)cancellable;
	/* a memory store (tests) opens none: nothing is kept across starts */
	if (job->value != NULL)
	{
		if (handle != NULL && !matrix_store_set_value(handle, job->key, job->value, &error))
			g_task_return_error(task, error);
		else
			g_task_return_boolean(task, TRUE);
		return;
	}
	value = handle != NULL ? matrix_store_get_value(handle, job->key, &error) : NULL;
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, value, g_free);
}

static void
run_store(
	LatticeAccountData *self,
	GTask              *task,
	const gchar        *key,
	const gchar        *value
){
	MatrixStore *store = self->client != NULL ? matrix_client_get_store(self->client) : NULL;
	StoreJob *job;

	if (store == NULL)
	{
		if (value != NULL)
			g_task_return_boolean(task, TRUE);
		else
			g_task_return_pointer(task, NULL, NULL);
		return;
	}
	job = g_new0(StoreJob, 1);
	job->store = g_object_ref(store);
	job->key = g_strdup(key);
	job->value = g_strdup(value);
	g_task_set_task_data(task, job, store_job_free);
	lattice_io_run_in_thread(task, store_in_thread);
}

static gpointer
read_value(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)task;
	(void)error;
	/* "" for nothing stored: NULL would read as no answer */
	return g_strdup(lattice_ipc_get_string(reply, "value") != NULL ? lattice_ipc_get_string(reply, "value") : "");
}

void
lattice_account_data_read_async(
	LatticeAccountData  *self,
	const gchar         *key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	if (self->client == NULL &&
	    lattice_remote_ask_internal(self->account, self, lattice_account_data_read_async, read_value, g_free, cancellable,
	                                callback, user_data, "account.store_get", "key", 's', key, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_data_read_async);
	run_store(self, task, key, NULL);
}

gchar *
lattice_account_data_read_finish(
	LatticeAccountData  *self,
	GAsyncResult        *result,
	GError             **error
){
	gchar *value;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	value = g_task_propagate_pointer(G_TASK(result), error);
	if (value != NULL && *value == '\0')
		g_clear_pointer(&value, g_free);
	return value;
}

void
lattice_account_data_write_async(
	LatticeAccountData  *self,
	const gchar         *key,
	const gchar         *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(value != NULL);
	if (self->client == NULL &&
	    lattice_remote_ask_internal(self->account, self, lattice_account_data_write_async, NULL, NULL, cancellable,
	                                callback, user_data, "account.store_set", "key", 's', key, "value", 's', value, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_data_write_async);
	run_store(self, task, key, value);
}

/* ── signals, and the copy in a client ───────────────────────────────── */

void
lattice_account_data_emit_indexed(
	LatticeAccountData *self
){
	g_signal_emit(self, signals[SIGNAL_INDEXED], 0);
	/* all that a daemon older than 0.62.0 tells its clients of a batch */
	if (self->client == NULL)
		lattice_account_data_emit_synced(self);
}

void
lattice_account_data_emit_synced(
	LatticeAccountData *self
){
	g_signal_emit(self, signals[SIGNAL_SYNCED], 0);
}

void
lattice_account_data_flush(
	LatticeAccountData *self
){
	g_signal_emit(self, signals[SIGNAL_FLUSH], 0);
}

void
lattice_account_data_emit_store_changed(
	LatticeAccountData *self,
	const gchar        *key
){
	g_signal_emit(self, signals[SIGNAL_STORE_CHANGED], 0, key);
}

JsonObject *
lattice_account_data_to_json(
	LatticeAccountData *self
){
	JsonObject *object = json_object_new();
	guint i;

	for (i = 0; ours[i] != NULL; i++)
	{
		JsonObject *content = lattice_account_data_get(self, ours[i]);

		if (content != NULL)
			json_object_set_object_member(object, ours[i], json_object_ref(content));
	}
	return object;
}

void
lattice_account_data_apply_json(
	LatticeAccountData *self,
	JsonObject         *object
){
	guint i;

	for (i = 0; ours[i] != NULL; i++)
	{
		JsonObject *content = lattice_ipc_get_object(object, ours[i]);
		JsonObject *had = g_hash_table_lookup(self->contents, ours[i]);

		if (content == NULL)
			continue;
		if (had != NULL)
		{
			g_autofree gchar *before = to_text(had);
			g_autofree gchar *now = to_text(content);

			if (g_strcmp0(before, now) == 0)
				continue;
		}
		g_hash_table_replace(self->contents, g_strdup(ours[i]), json_object_ref(content));
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0, ours[i]);
	}
}
