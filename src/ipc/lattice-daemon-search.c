/* lattice-daemon-search.c - reaches, indexing, scheduled messages and lattice's own data, for the clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A search reach (how far back a chat can be searched, and fetching
 * further) belongs to the client that searches: it is made for it, only
 * it hears of it, and it goes with it, which ends a fetch that runs.
 */

#include "lattice.h"
#include "account/lattice-account-data-private.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-daemon-private.h"
#include "ipc/lattice-remote-private.h"

#include <string.h>

/* searches one client may have open */
#define MAX_REACHES (32)

/* ── reaches ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeSearchReach *reach;     /* ref */
	LatticeIpcLink     *link;      /* ref: the client's */
	gchar              *account;
	gchar              *id;
} Reach;

void
lattice_daemon_reach_free(
	gpointer data
){
	Reach *r = data;

	g_signal_handlers_disconnect_by_data(r->reach, r);
	g_object_unref(r->reach);
	g_object_unref(r->link);
	g_free(r->account);
	g_free(r->id);
	g_free(r);
}

static void
send_reach(
	Reach       *r,
	const gchar *event
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "account", r->account);
	lattice_ipc_set_string(params, "id", r->id);
	json_object_set_object_member(params, "reach", lattice_search_reach_to_json_internal(r->reach));
	lattice_ipc_link_notify(r->link, event, params);
}

static void
on_reach_changed(
	LatticeSearchReach *reach,
	gpointer            user_data
){
	(void)reach;
	send_reach(user_data, "reach.changed");
}

static void
on_reach_fetched(
	LatticeSearchReach *reach,
	gpointer            user_data
){
	(void)reach;
	send_reach(user_data, "reach.fetched");
}

static void
refuse(
	LatticeIpcCall *call,
	LatticeError    code,
	const gchar    *text
){
	lattice_ipc_call_fail(call, g_error_new_literal(LATTICE_ERROR, code, text));
}

static void
run_reach(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	Reach *r;

	if (id == NULL || strlen(id) > 64)
	{
		refuse(call, LATTICE_ERROR_INVALID, "a search needs an id");
		return;
	}
	if (strcmp(method, "reach.open") == 0)
	{
		if (room_id == NULL || g_hash_table_size(peer->reaches) >= MAX_REACHES)
		{
			refuse(call, LATTICE_ERROR_DENIED, room_id == NULL ? "no room named" : "too many searches at once");
			return;
		}
		r = g_new0(Reach, 1);
		r->reach = lattice_search_reach_new(lattice_daemon_get_app_internal(peer->daemon), room_id);
		r->link = g_object_ref(peer->link);
		r->account = g_strdup(lattice_account_get_user_id(lattice_watch_get_account(watch)));
		r->id = g_strdup(id);
		g_signal_connect(r->reach, "changed", G_CALLBACK(on_reach_changed), r);
		g_signal_connect(r->reach, "fetched", G_CALLBACK(on_reach_fetched), r);
		g_hash_table_replace(peer->reaches, r->id, r);
		send_reach(r, "reach.changed");
	}
	else if (strcmp(method, "reach.close") == 0)
		g_hash_table_remove(peer->reaches, id);
	else
	{
		r = g_hash_table_lookup(peer->reaches, id);
		if (r == NULL)
		{
			refuse(call, LATTICE_ERROR_NOT_FOUND, "no such search");
			return;
		}
		if (strcmp(method, "reach.fetch") == 0)
			lattice_search_reach_fetch(r->reach);
		else
			lattice_search_reach_stop(r->reach);
	}
	lattice_ipc_call_return(call, NULL);
}

/* ── the index of one room ───────────────────────────────────────────── */

static void
on_indexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeIpcCall *call = user_data;
	GError *error = NULL;
	gint64 rows = lattice_account_index_room_finish_internal(LATTICE_ACCOUNT(source), result, &error);
	JsonObject *object;

	if (rows < 0)
	{
		lattice_ipc_call_fail(call, error);
		return;
	}
	object = json_object_new();
	json_object_set_int_member(object, "rows", rows);
	lattice_ipc_call_return(call, object);
}

/* ── dashboards, smart folders ───────────────────────────────────────── */

static void
on_data_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;

	if (lattice_account_data_finish(LATTICE_ACCOUNT_DATA(source), result, &error))
		lattice_ipc_call_return(user_data, NULL);
	else
		lattice_ipc_call_fail(user_data, error);
}

typedef struct
{
	LatticeIpcCall *call;
	gchar          *key;
} Write;

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree Write *write = user_data;
	g_autofree gchar *key = write->key;

	/* the other clients, and the daemon's own watches */
	lattice_account_data_emit_store_changed(LATTICE_ACCOUNT_DATA(source), key);
	on_data_done(source, result, write->call);
}

static void
on_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GError *error = NULL;
	g_autofree gchar *value = lattice_account_data_read_finish(LATTICE_ACCOUNT_DATA(source), result, &error);
	JsonObject *object;

	if (error != NULL)
	{
		lattice_ipc_call_fail(user_data, error);
		return;
	}
	object = json_object_new();
	lattice_ipc_set_string(object, "value", value);
	lattice_ipc_call_return(user_data, object);
}

static void
run_data(
	LatticeWatch   *watch,
	const gchar    *method,
	LatticeIpcCall *call,
	JsonObject     *params
){
	LatticeAccountData *data = lattice_account_get_data_internal(lattice_watch_get_account(watch));
	const gchar *type = lattice_ipc_get_string(params, "type");
	const gchar *key = lattice_ipc_get_string(params, "key");
	const gchar *text = lattice_ipc_get_string(params, "content");
	const gchar *value = lattice_ipc_get_string(params, "value");

	if (data == NULL)
	{
		refuse(call, LATTICE_ERROR_FAILED, "not signed in");
		return;
	}
	if (!lattice_account_data_is_ours(type != NULL ? type : key))
	{
		refuse(call, LATTICE_ERROR_DENIED, "only what lattice itself stores");
		return;
	}
	if (strcmp(method, "account.data_set") == 0 && type != NULL && text != NULL)
	{
		g_autoptr(JsonNode) node = json_from_string(text, NULL);

		if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
			refuse(call, LATTICE_ERROR_INVALID, "not a JSON object");
		else
			lattice_account_data_set_async(data, type, json_node_get_object(node),
			                               lattice_ipc_call_get_cancellable(call), on_data_done, call);
	}
	else if (strcmp(method, "account.store_get") == 0 && key != NULL)
		lattice_account_data_read_async(data, key, lattice_ipc_call_get_cancellable(call), on_read, call);
	else if (strcmp(method, "account.store_set") == 0 && key != NULL && value != NULL)
	{
		Write *write = g_new0(Write, 1);

		write->call = call;
		write->key = g_strdup(key);
		lattice_account_data_write_async(data, key, value, NULL, on_written, write);
	}
	else
		refuse(call, LATTICE_ERROR_INVALID, "something is missing");
}

/* ── the methods ─────────────────────────────────────────────────────── */

void
lattice_daemon_search_run(
	LatticePeer    *peer,
	LatticeWatch   *watch,
	LatticeIpcCall *call,
	JsonObject     *params
){
	const gchar *method = lattice_ipc_call_get_method(call);
	LatticeAccount *account = lattice_watch_get_account(watch);
	const gchar *id = lattice_ipc_get_string(params, "id");
	const gchar *room_id = lattice_ipc_get_string(params, "room");
	GError *error = NULL;
	gboolean ok;

	/* what was edited before the lock closed is still stored */
	if (peer->locked && strcmp(method, "reach.close") != 0 && strcmp(method, "reach.stop") != 0 &&
	    !g_str_has_prefix(method, "account."))
	{
		refuse(call, LATTICE_ERROR_DENIED, "lattice is locked");
		return;
	}
	if (g_str_has_prefix(method, "reach."))
		run_reach(peer, watch, method, call, params);
	else if (g_str_has_prefix(method, "account."))
		run_data(watch, method, call, params);
	else if (strcmp(method, "search.index_room") == 0)
	{
		if (room_id == NULL)
			refuse(call, LATTICE_ERROR_INVALID, "no room named");
		else
			lattice_account_index_room_async_internal(account, room_id,
			                                          (guint)CLAMP(lattice_ipc_get_int(params, "days", 0), 0, 36500),
			                                          lattice_ipc_call_get_cancellable(call), on_indexed, call);
	}
	else
	{
		if (strcmp(method, "live.open") == 0)
			ok = lattice_watch_open_live(watch, peer, room_id, &error);
		else if (strcmp(method, "scheduled.send_now") == 0)
			ok = lattice_account_send_scheduled_now(account, id, &error);
		else if (strcmp(method, "held.send") == 0)
			ok = lattice_account_send_held(account, room_id, &error);
		else if (strcmp(method, "held.discard") == 0)
			ok = lattice_account_discard_held(account, room_id, &error);
		else
		{
			g_autofree gchar *body = lattice_account_cancel_scheduled(account, id, &error);

			ok = body != NULL;
		}
		if (ok)
			lattice_ipc_call_return(call, NULL);
		else
			lattice_ipc_call_fail(call, error);
	}
}
