/* lattice-test-e2ee.h - a multi-device homeserver for lattice's end-to-end encryption tests
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Ported from matrix-glib's tests/mock-e2ee.c onto lattice's ThServer
 * (lattice-test-homeserver.h, itself on matrix-glib's in-process mock on
 * 127.0.0.1).  matrix-glib's version drives sync through private entry
 * points; lattice tests may not, so this one serves real /sync long polls
 * built from the server state, and LatticeAccounts talk to it exactly as
 * they would to a homeserver:
 *
 *   - every POST /login makes a new device (ALICE1, ALICE2, BOB1, ...) and
 *     token, so one user can sign in on several sessions;
 *   - key upload, query (with cross-signing keys and signatures), claim
 *     (one-time keys, then the fallback key), to-device inboxes,
 *     cross-signing upload behind user-interactive auth (m.login.password
 *     with the user's ThServer password), signature uploads;
 *   - global account data (secret storage), delivered through sync too;
 *   - encrypted rooms with a shared timeline, /members, key backup;
 *   - media: uploads are kept by content URI and served back (both the
 *     authenticated v1 and the legacy v3 download paths);
 *   - the device list (GET /devices, PUT /devices/{id},
 *     POST /delete_devices behind the same auth);
 *   - dehydrated devices (MSC3814): PUT/GET/DELETE dehydrated_device
 *     (the PUT publishes its keys like /keys/upload) and the paged
 *     to-device inbox of the dehydrated device (ported from matrix-glib's
 *     tests/mock-e2ee.c).
 *
 * A /sync answers at once when something is pending for that device,
 * else it is held for at most E2_POLL_MS and answered empty; any change
 * to the server state answers held polls that now have something.
 */

#ifndef LATTICE_TEST_E2EE_H
#define LATTICE_TEST_E2EE_H

#include "lattice-test-homeserver.h"

#define E2_ROOM     "!secret:mock.test"
#define E2_POLL_MS  (100)

typedef struct _E2Server E2Server;

typedef struct
{
	E2Server          *server;
	gchar             *token;
	SoupServerMessage *msg;
	guint              timeout_id;
} E2Poll;

struct _E2Server
{
	ThServer   *th;
	GHashTable *tokens;        /* token -> "user|device" */
	GHashTable *first;         /* tokens that had their first sync */
	JsonObject *device_keys;   /* user -> {device -> keys} */
	JsonObject *device_names;  /* "user|device" -> display name */
	JsonObject *otks;          /* "user|device" -> {key_id -> key} */
	JsonObject *fallbacks;     /* "user|device" -> {key_id -> key} */
	JsonObject *xsign;         /* user -> {master, self_signing, user_signing} */
	JsonObject *inbox;         /* "user|device" -> [to-device events] */
	JsonObject *changed;       /* "user|device" -> {user -> true} */
	JsonObject *rooms;         /* room -> {members: [...], events: [...]} */
	JsonObject *cursors;       /* "user|device|room" -> delivered count */
	JsonObject *account_data;  /* user -> {type -> content} */
	JsonObject *ad_pending;    /* "user|device" -> {type -> true} */
	JsonObject *backup;        /* current version info, or NULL */
	JsonObject *backup_keys;
	JsonObject *dehydrated;    /* user -> {device_id, device_data} (MSC3814) */
	GHashTable *media;         /* media id -> GBytes */
	GPtrArray  *polls;         /* E2Poll */
	guint       next_event;
	guint       next_backup;
	guint       next_media;
	gboolean    lazy_members;    /* /sync says how many joined; a member without an event is only in /members */
	JsonObject *context_event;   /* what /context answers with, or NULL */
	guint       logins;
	guint       uia_rounds;
	gboolean    hold_to_device;
	const gchar *refuse_data;  /* PUTs of this account data type are refused */
	gboolean    refuse_backup; /* so is a new key backup */
	gboolean    events_down;   /* the dehydrated device's events are answered 500 */
	gboolean    sends_down;    /* sends are answered 502 */
	guint       sends_tried;
	guint       timeline_limit; /* sync sends at most this many events of a room (0: all), limited */
};

/* ── JSON helpers ────────────────────────────────────────────────────── */

static gchar *
e2_pair(
	const gchar *a,
	const gchar *b
){
	return g_strconcat(a, "|", b, NULL);
}

static JsonObject *
e2_child(
	JsonObject  *parent,
	const gchar *name
){
	JsonObject *child;

	if (json_object_has_member(parent, name))
		return json_object_get_object_member(parent, name);
	child = json_object_new();
	json_object_set_object_member(parent, name, child);
	return child;
}

static JsonArray *
e2_array(
	JsonObject  *parent,
	const gchar *name
){
	JsonArray *array;

	if (json_object_has_member(parent, name))
		return json_object_get_array_member(parent, name);
	array = json_array_new();
	json_object_set_array_member(parent, name, array);
	return array;
}

static JsonObject *
e2_parse(
	const gchar *text
){
	g_autoptr(JsonParser) parser = NULL;

	parser = json_parser_new();
	if (text == NULL || !json_parser_load_from_data(parser, text, -1, NULL) ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
		return json_object_new();
	return json_object_ref(json_node_get_object(json_parser_get_root(parser)));
}

static JsonObject *
e2_copy(
	JsonObject *object
){
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *text = NULL;

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, object);
	text = json_to_string(node, FALSE);
	return e2_parse(text);
}

static gchar *
e2_text(
	JsonObject *object
){
	g_autoptr(JsonNode) node = NULL;

	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, object);
	return json_to_string(node, FALSE);
}

static void
e2_reply(
	SoupServerMessage *msg,
	guint              status,
	JsonObject        *body
){
	g_autofree gchar *text = e2_text(body);

	th_respond(msg, status, text);
}

/* "user|device" of the caller, or NULL. */
static const gchar *
e2_caller(
	E2Server          *server,
	const MockRequest *request
){
	const gchar *token = th_token_of(request);

	return (token != NULL) ? g_hash_table_lookup(server->tokens, token) : NULL;
}

static gchar *
e2_caller_user(
	E2Server          *server,
	const MockRequest *request
){
	const gchar *pair = e2_caller(server, request);

	g_assert_nonnull(pair);
	return g_strndup(pair, strchr(pair, '|') - pair);
}

static void e2_kick(E2Server *server);

/* Every device hears that @user's keys changed. */
static void
e2_mark_changed(
	E2Server    *server,
	const gchar *user
){
	GHashTableIter iter;
	gpointer value;

	g_hash_table_iter_init(&iter, server->tokens);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		json_object_set_boolean_member(e2_child(server->changed, value), user, TRUE);
}

/* ── login, devices, user-interactive auth ───────────────────────────── */

static const gchar *
e2_password_of(
	const gchar *user
){
	if (g_strcmp0(user, TH_ALICE) == 0)
		return "correct horse";
	if (g_strcmp0(user, TH_BOB) == 0)
		return "battery staple";
	return NULL;
}

static void
h_login(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *device = NULL;
	g_autofree gchar *token = NULL;
	JsonObject *identifier;
	const gchar *user;
	const gchar *who;

	server = user_data;
	body = e2_parse(request->body);
	/* single sign-on: the scripted login token is alice's (as th_login_handler) */
	if (g_strcmp0(json_object_get_string_member_with_default(body, "type", ""), "m.login.token") == 0)
	{
		who = g_strcmp0(json_object_get_string_member_with_default(body, "token", ""), TH_SSO_TOKEN) == 0
		      ? TH_ALICE : NULL;
		if (who == NULL)
		{
			th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid login token\"}");
			return;
		}
	}
	else
	{
		identifier = json_object_has_member(body, "identifier") ? json_object_get_object_member(body, "identifier")
		                                                        : NULL;
		user = (identifier != NULL) ? json_object_get_string_member_with_default(identifier, "user", "") : "";
		who = (g_strcmp0(user, "alice") == 0 || g_strcmp0(user, TH_ALICE) == 0) ? TH_ALICE
		      : (g_strcmp0(user, "bob") == 0 || g_strcmp0(user, TH_BOB) == 0) ? TH_BOB : NULL;
		if (who != NULL && g_strcmp0(json_object_get_string_member_with_default(body, "password", ""),
		                             e2_password_of(who)) != 0)
			who = NULL;
	}
	if (who == NULL)
	{
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid username or password\"}");
		return;
	}
	server->logins++;
	device = g_strdup_printf("%s%u", g_strcmp0(who, TH_ALICE) == 0 ? "ALICE" : "BOB", server->logins);
	token = g_strdup_printf("syt_%s_%u_SECRETTOKEN", g_strcmp0(who, TH_ALICE) == 0 ? "alice" : "bob",
	                        server->logins);
	g_hash_table_replace(server->tokens, g_strdup(token), e2_pair(who, device));
	reply = json_object_new();
	json_object_set_string_member(reply, "user_id", who);
	json_object_set_string_member(reply, "access_token", token);
	json_object_set_string_member(reply, "device_id", device);
	e2_reply(msg, 200, reply);
}

/* The token a device got (for th_sync_idle-style waits), or NULL. */
G_GNUC_UNUSED static const gchar *
e2_token_of(
	E2Server    *server,
	const gchar *user,
	const gchar *device
){
	GHashTableIter iter;
	gpointer key;
	gpointer value;
	g_autofree gchar *pair = e2_pair(user, device);

	g_hash_table_iter_init(&iter, server->tokens);
	while (g_hash_table_iter_next(&iter, &key, &value))
		if (g_strcmp0(value, pair) == 0)
			return key;
	return NULL;
}

/* m.login.password with the caller's password, else a 401 challenge. */
static gboolean
e2_uia_ok(
	E2Server          *server,
	SoupServerMessage *msg,
	const MockRequest *request,
	JsonObject        *body
){
	g_autofree gchar *user = e2_caller_user(server, request);
	JsonObject *auth;

	server->uia_rounds++;
	auth = json_object_has_member(body, "auth") ? json_object_get_object_member(body, "auth") : NULL;
	if (auth != NULL && g_strcmp0(json_object_get_string_member_with_default(auth, "type", ""),
	                              "m.login.password") == 0 &&
	    g_strcmp0(json_object_get_string_member_with_default(auth, "password", ""), e2_password_of(user)) == 0)
		return TRUE;
	th_respond(msg, 401, auth == NULL
	           ? "{\"flows\":[{\"stages\":[\"m.login.password\"]}],\"params\":{},\"session\":\"uia1\"}"
	           : "{\"flows\":[{\"stages\":[\"m.login.password\"]}],\"params\":{},\"session\":\"uia1\","
	             "\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid password\"}");
	return FALSE;
}

static void
h_devices(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autofree gchar *user = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonArray *list;
	JsonObject *mine;
	GList *ids;
	GList *l;

	server = user_data;
	user = e2_caller_user(server, request);
	if (g_strcmp0(request->method, "PUT") == 0)
	{
		g_autoptr(JsonObject) body = e2_parse(request->body);
		g_autofree gchar *pair = e2_pair(user, request->path + strlen("/_matrix/client/v3/devices/"));

		json_object_set_string_member(server->device_names, pair,
		                              json_object_get_string_member_with_default(body, "display_name", ""));
		th_respond(msg, 200, "{}");
		return;
	}
	reply = json_object_new();
	list = json_array_new();
	mine = json_object_has_member(server->device_keys, user) ? json_object_get_object_member(server->device_keys, user)
	                                                         : NULL;
	ids = (mine != NULL) ? json_object_get_members(mine) : NULL;
	for (l = ids; l != NULL; l = l->next)
	{
		JsonObject *entry = json_object_new();
		g_autofree gchar *pair = e2_pair(user, l->data);

		json_object_set_string_member(entry, "device_id", l->data);
		if (json_object_has_member(server->device_names, pair))
			json_object_set_string_member(entry, "display_name",
			                              json_object_get_string_member(server->device_names, pair));
		json_object_set_int_member(entry, "last_seen_ts", 1700000000000);
		json_array_add_object_element(list, entry);
	}
	g_list_free(ids);
	json_object_set_array_member(reply, "devices", list);
	e2_reply(msg, 200, reply);
}

static void
h_delete_devices(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *user = NULL;
	JsonArray *ids;
	guint i;

	server = user_data;
	body = e2_parse(request->body);
	if (!e2_uia_ok(server, msg, request, body))
		return;
	user = e2_caller_user(server, request);
	ids = json_object_has_member(body, "devices") ? json_object_get_array_member(body, "devices") : NULL;
	for (i = 0; ids != NULL && i < json_array_get_length(ids); i++)
		if (json_object_has_member(server->device_keys, user))
			json_object_remove_member(json_object_get_object_member(server->device_keys, user),
			                          json_array_get_string_element(ids, i));
	e2_mark_changed(server, user);
	th_respond(msg, 200, "{}");
	e2_kick(server);
}

/* ── keys ────────────────────────────────────────────────────────────── */

/* ── dehydrated devices (MSC3814) ────────────────────────────────────── */

#define E2_DEHYDRATED_PATH "/_matrix/client/unstable/org.matrix.msc3814.v1/dehydrated_device"

/* Forgets @user's dehydrated device: record, keys, OTKs and inbox. */
static void
e2_drop_dehydrated(
	E2Server    *server,
	const gchar *user
){
	g_autofree gchar *pair = NULL;
	JsonObject *record;
	const gchar *device_id;

	if (!json_object_has_member(server->dehydrated, user))
		return;
	record = json_object_get_object_member(server->dehydrated, user);
	device_id = json_object_get_string_member(record, "device_id");
	pair = e2_pair(user, device_id);
	if (json_object_has_member(server->device_keys, user))
		json_object_remove_member(json_object_get_object_member(server->device_keys, user), device_id);
	if (json_object_has_member(server->otks, pair))
		json_object_remove_member(server->otks, pair);
	if (json_object_has_member(server->fallbacks, pair))
		json_object_remove_member(server->fallbacks, pair);
	if (json_object_has_member(server->inbox, pair))
		json_object_remove_member(server->inbox, pair);
	json_object_remove_member(server->dehydrated, user);
	e2_mark_changed(server, user);
}

static void
h_dehydrated(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autofree gchar *user = NULL;
	g_autofree gchar *reply = NULL;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *pair = NULL;
	JsonObject *record;
	JsonObject *mine;
	JsonObject *otks;
	const gchar *device_id;
	GList *members;
	GList *l;

	server = user_data;
	user = e2_caller_user(server, request);
	if (strcmp(request->method, "GET") == 0 || strcmp(request->method, "DELETE") == 0)
	{
		if (!json_object_has_member(server->dehydrated, user))
		{
			th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"No dehydrated device\"}");
			return;
		}
		record = json_object_get_object_member(server->dehydrated, user);
		if (strcmp(request->method, "GET") == 0)
		{
			e2_reply(msg, 200, record);
			return;
		}
		reply = g_strdup_printf("{\"device_id\":\"%s\"}", json_object_get_string_member(record, "device_id"));
		e2_drop_dehydrated(server, user);
		th_respond(msg, 200, reply);
		e2_kick(server);
		return;
	}

	/* PUT: replaces any previous one, publishes keys like /keys/upload */
	body = e2_parse(request->body);
	if (!json_object_has_member(body, "device_keys") || !json_object_has_member(body, "device_data"))
	{
		th_respond(msg, 400, "{\"errcode\":\"M_BAD_JSON\",\"error\":\"missing fields\"}");
		return;
	}
	e2_drop_dehydrated(server, user);
	device_id = json_object_get_string_member(body, "device_id");
	record = json_object_new();
	json_object_set_string_member(record, "device_id", device_id);
	json_object_set_object_member(record, "device_data", e2_copy(json_object_get_object_member(body, "device_data")));
	json_object_set_object_member(server->dehydrated, user, record);
	json_object_set_object_member(e2_child(server->device_keys, user), device_id,
	                              e2_copy(json_object_get_object_member(body, "device_keys")));
	pair = e2_pair(user, device_id);
	mine = e2_child(server->otks, pair);
	otks = json_object_has_member(body, "one_time_keys") ? json_object_get_object_member(body, "one_time_keys")
	                                                       : NULL;
	members = otks != NULL ? json_object_get_members(otks) : NULL;
	for (l = members; l != NULL; l = l->next)
		json_object_set_object_member(mine, l->data, e2_copy(json_object_get_object_member(otks, l->data)));
	g_list_free(members);
	if (json_object_has_member(body, "fallback_keys"))
		json_object_set_object_member(server->fallbacks, pair,
		                              e2_copy(json_object_get_object_member(body, "fallback_keys")));
	e2_mark_changed(server, user);
	reply = g_strdup_printf("{\"device_id\":\"%s\"}", device_id);
	th_respond(msg, 200, reply);
	e2_kick(server);
}

/* GET .../dehydrated_device/{id}/events?from=dN: pages of the inbox. */
static void
h_dehydrated_events(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autofree gchar *user = NULL;
	g_autofree gchar *raw_id = NULL;
	g_autofree gchar *device_id = NULL;
	g_autofree gchar *pair = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonArray *inbox;
	JsonArray *page;
	const gchar *rest;
	guint from;
	guint i;

	server = user_data;
	user = e2_caller_user(server, request);
	if (server->events_down)
	{
		th_respond(msg, 500, "{\"errcode\":\"M_UNKNOWN\",\"error\":\"not now\"}");
		return;
	}
	rest = request->path + strlen(E2_DEHYDRATED_PATH "/");
	g_assert_true(g_str_has_suffix(rest, "/events"));
	raw_id = g_strndup(rest, strlen(rest) - strlen("/events"));
	device_id = g_uri_unescape_string(raw_id, NULL);
	if (!json_object_has_member(server->dehydrated, user) ||
	    g_strcmp0(json_object_get_string_member(json_object_get_object_member(server->dehydrated, user),
	                                            "device_id"), device_id) != 0)
	{
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not your dehydrated device\"}");
		return;
	}
	pair = e2_pair(user, device_id);
	inbox = json_object_has_member(server->inbox, pair) ? json_object_get_array_member(server->inbox, pair) : NULL;
	from = (request->query != NULL && g_str_has_prefix(request->query, "from=d"))
	       ? (guint)g_ascii_strtoull(request->query + 6, NULL, 10) : 0;
	reply = json_object_new();
	page = json_array_new();
	for (i = from; inbox != NULL && i < json_array_get_length(inbox) && i < from + 100; i++)
		json_array_add_object_element(page, e2_copy(json_array_get_object_element(inbox, i)));
	json_object_set_array_member(reply, "events", page);
	if (inbox != NULL && from + 100 < json_array_get_length(inbox))
	{
		g_autofree gchar *next = g_strdup_printf("d%u", from + 100);

		json_object_set_string_member(reply, "next_batch", next);
	}
	e2_reply(msg, 200, reply);
}

static void
h_keys_upload(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonObject *counts;
	JsonObject *mine;
	JsonObject *otks;
	const gchar *pair;
	GList *members;
	GList *l;

	server = user_data;
	pair = e2_caller(server, request);
	g_assert_nonnull(pair);
	body = e2_parse(request->body);
	if (json_object_has_member(body, "device_keys"))
	{
		JsonObject *keys = json_object_get_object_member(body, "device_keys");
		const gchar *user = json_object_get_string_member(keys, "user_id");

		json_object_set_object_member(e2_child(server->device_keys, user),
		                              json_object_get_string_member(keys, "device_id"), e2_copy(keys));
		e2_mark_changed(server, user);
	}
	mine = e2_child(server->otks, pair);
	otks = json_object_has_member(body, "one_time_keys") ? json_object_get_object_member(body, "one_time_keys") : NULL;
	members = (otks != NULL) ? json_object_get_members(otks) : NULL;
	for (l = members; l != NULL; l = l->next)
		json_object_set_object_member(mine, l->data, e2_copy(json_object_get_object_member(otks, l->data)));
	g_list_free(members);
	if (json_object_has_member(body, "fallback_keys"))
		json_object_set_object_member(server->fallbacks, pair,
		                              e2_copy(json_object_get_object_member(body, "fallback_keys")));
	reply = json_object_new();
	counts = json_object_new();
	json_object_set_int_member(counts, "signed_curve25519", json_object_get_size(mine));
	json_object_set_object_member(reply, "one_time_key_counts", counts);
	e2_reply(msg, 200, reply);
	e2_kick(server);
}

static void
h_keys_query(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *caller = NULL;
	JsonObject *wanted;
	JsonObject *devices;
	GList *users;
	GList *l;
	static const gchar *const kinds[] = { "master", "self_signing", "user_signing" };
	static const gchar *const outs[] = { "master_keys", "self_signing_keys", "user_signing_keys" };

	server = user_data;
	caller = e2_caller_user(server, request);
	body = e2_parse(request->body);
	wanted = e2_child(body, "device_keys");
	reply = json_object_new();
	devices = e2_child(reply, "device_keys");
	users = json_object_get_members(wanted);
	for (l = users; l != NULL; l = l->next)
	{
		const gchar *user = l->data;
		guint k;

		json_object_set_object_member(devices, user, json_object_has_member(server->device_keys, user)
		                              ? e2_copy(json_object_get_object_member(server->device_keys, user))
		                              : json_object_new());
		for (k = 0; k < 3; k++)
		{
			JsonObject *xs;

			if (!json_object_has_member(server->xsign, user))
				continue;
			xs = json_object_get_object_member(server->xsign, user);
			if (!json_object_has_member(xs, kinds[k]) || (k == 2 && g_strcmp0(user, caller) != 0))
				continue;
			json_object_set_object_member(e2_child(reply, outs[k]), user,
			                              e2_copy(json_object_get_object_member(xs, kinds[k])));
		}
	}
	g_list_free(users);
	json_object_set_object_member(reply, "failures", json_object_new());
	e2_reply(msg, 200, reply);
}

static void
h_keys_claim(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonObject *wanted;
	JsonObject *out;
	GList *users;
	GList *l;

	server = user_data;
	body = e2_parse(request->body);
	wanted = e2_child(body, "one_time_keys");
	reply = json_object_new();
	out = e2_child(reply, "one_time_keys");
	users = json_object_get_members(wanted);
	for (l = users; l != NULL; l = l->next)
	{
		GList *devs = json_object_get_members(json_object_get_object_member(wanted, l->data));
		GList *d;

		for (d = devs; d != NULL; d = d->next)
		{
			g_autofree gchar *pair = e2_pair(l->data, d->data);
			JsonObject *pool = json_object_has_member(server->otks, pair)
			                   ? json_object_get_object_member(server->otks, pair) : NULL;
			GList *ids = (pool != NULL) ? json_object_get_members(pool) : NULL;

			if (ids != NULL)
			{
				JsonObject *claimed = json_object_new();

				json_object_set_object_member(claimed, ids->data, e2_copy(json_object_get_object_member(pool,
				                                                                                       ids->data)));
				json_object_remove_member(pool, ids->data);
				json_object_set_object_member(e2_child(out, l->data), d->data, claimed);
			}
			else if (json_object_has_member(server->fallbacks, pair))
				json_object_set_object_member(e2_child(out, l->data), d->data,
				                              e2_copy(json_object_get_object_member(server->fallbacks, pair)));
			g_list_free(ids);
		}
		g_list_free(devs);
	}
	g_list_free(users);
	json_object_set_object_member(reply, "failures", json_object_new());
	e2_reply(msg, 200, reply);
}

static void
h_send_to_device(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *sender = NULL;
	g_auto(GStrv) parts = NULL;
	JsonObject *messages;
	GList *users;
	GList *l;

	server = user_data;
	sender = e2_caller_user(server, request);
	parts = g_strsplit(request->path, "/", -1);   /* /_matrix/client/v3/sendToDevice/{type}/{txn} */
	body = e2_parse(request->body);
	messages = e2_child(body, "messages");
	users = json_object_get_members(messages);
	for (l = users; l != NULL; l = l->next)
	{
		JsonObject *per_user = json_object_get_object_member(messages, l->data);
		GList *devs = json_object_get_members(per_user);
		GList *d;

		for (d = devs; d != NULL; d = d->next)
		{
			JsonObject *targets = json_object_has_member(server->device_keys, l->data)
			                      ? json_object_get_object_member(server->device_keys, l->data) : NULL;
			GList *all = (strcmp(d->data, "*") == 0 && targets != NULL) ? json_object_get_members(targets)
			             : g_list_prepend(NULL, d->data);
			GList *t;

			for (t = all; t != NULL; t = t->next)
			{
				g_autofree gchar *pair = e2_pair(l->data, t->data);
				JsonObject *event = json_object_new();

				json_object_set_string_member(event, "type", parts[5]);
				json_object_set_string_member(event, "sender", sender);
				json_object_set_object_member(event, "content",
				                              e2_copy(json_object_get_object_member(per_user, d->data)));
				json_array_add_object_element(e2_array(server->inbox, pair), event);
			}
			g_list_free(all);
		}
		g_list_free(devs);
	}
	g_list_free(users);
	th_respond(msg, 200, "{}");
	e2_kick(server);
}

static void
h_device_signing(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *user = NULL;
	JsonObject *xs;

	server = user_data;
	body = e2_parse(request->body);
	if (!e2_uia_ok(server, msg, request, body))
		return;
	user = e2_caller_user(server, request);
	xs = json_object_new();
	json_object_set_object_member(xs, "master", e2_copy(json_object_get_object_member(body, "master_key")));
	json_object_set_object_member(xs, "self_signing", e2_copy(json_object_get_object_member(body, "self_signing_key")));
	json_object_set_object_member(xs, "user_signing", e2_copy(json_object_get_object_member(body, "user_signing_key")));
	json_object_set_object_member(server->xsign, user, xs);
	e2_mark_changed(server, user);
	th_respond(msg, 200, "{}");
	e2_kick(server);
}

static void
e2_merge_signatures(
	JsonObject *stored,
	JsonObject *signed_object
){
	JsonObject *from;
	JsonObject *into;
	GList *users;
	GList *l;

	if (!json_object_has_member(signed_object, "signatures"))
		return;
	from = json_object_get_object_member(signed_object, "signatures");
	into = e2_child(stored, "signatures");
	users = json_object_get_members(from);
	for (l = users; l != NULL; l = l->next)
	{
		JsonObject *src = json_object_get_object_member(from, l->data);
		JsonObject *dst = e2_child(into, l->data);
		GList *keys = json_object_get_members(src);
		GList *k;

		for (k = keys; k != NULL; k = k->next)
			json_object_set_string_member(dst, k->data, json_object_get_string_member(src, k->data));
		g_list_free(keys);
	}
	g_list_free(users);
}

static void
h_signatures_upload(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	GList *users;
	GList *l;

	server = user_data;
	body = e2_parse(request->body);
	users = json_object_get_members(body);
	for (l = users; l != NULL; l = l->next)
	{
		JsonObject *targets = json_object_get_object_member(body, l->data);
		GList *ids = json_object_get_members(targets);
		GList *i;

		for (i = ids; i != NULL; i = i->next)
		{
			JsonObject *stored = NULL;
			JsonObject *xs;

			if (json_object_has_member(server->device_keys, l->data) &&
			    json_object_has_member(json_object_get_object_member(server->device_keys, l->data), i->data))
				stored = json_object_get_object_member(json_object_get_object_member(server->device_keys, l->data),
				                                       i->data);
			xs = json_object_has_member(server->xsign, l->data) ? json_object_get_object_member(server->xsign, l->data)
			                                                   : NULL;
			if (stored == NULL && xs != NULL)
			{
				g_autofree gchar *key_id = g_strconcat("ed25519:", (const gchar *)i->data, NULL);
				JsonObject *master = json_object_get_object_member(xs, "master");

				if (json_object_has_member(json_object_get_object_member(master, "keys"), key_id))
					stored = master;
			}
			if (stored != NULL)
				e2_merge_signatures(stored, json_object_get_object_member(targets, i->data));
		}
		g_list_free(ids);
		e2_mark_changed(server, l->data);
	}
	g_list_free(users);
	th_respond(msg, 200, "{\"failures\":{}}");
	e2_kick(server);
}

/* ── account data, rooms, backup, media ──────────────────────────────── */

static void
h_user(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_auto(GStrv) parts = NULL;
	JsonObject *mine;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	server = user_data;
	/* /_matrix/client/v3/user/{user}/account_data/{type}; filters and room data are canned */
	parts = g_strsplit(request->path, "/", -1);
	if (g_strv_length(parts) != 8 || g_strcmp0(parts[6], "account_data") != 0)
	{
		th_respond(msg, 200, g_strcmp0(request->method, "POST") == 0 ? "{\"filter_id\":\"f1\"}" : "{}");
		return;
	}
	mine = e2_child(server->account_data, parts[5]);
	if (g_strcmp0(request->method, "PUT") == 0)
	{
		g_autofree gchar *prefix = g_strconcat(parts[5], "|", NULL);

		if (g_strcmp0(server->refuse_data, parts[7]) == 0)
		{
			th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not now\"}");
			return;
		}
		json_object_set_object_member(mine, parts[7], e2_parse(request->body));
		g_hash_table_iter_init(&iter, server->tokens);
		while (g_hash_table_iter_next(&iter, &key, &value))
			if (g_str_has_prefix(value, prefix))
				json_object_set_boolean_member(e2_child(server->ad_pending, value), parts[7], TRUE);
		th_respond(msg, 200, "{}");
		e2_kick(server);
		return;
	}
	if (!json_object_has_member(mine, parts[7]))
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no such account data\"}");
		return;
	}
	e2_reply(msg, 200, json_object_get_object_member(mine, parts[7]));
}

static void
h_rooms_put(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *sender = NULL;
	g_autofree gchar *event_id = NULL;
	g_autofree gchar *reply = NULL;
	JsonObject *event;

	server = user_data;
	parts = g_strsplit(request->path, "/", -1);   /* /_matrix/client/v3/rooms/{room}/send/{type}/{txn} */
	if (g_strv_length(parts) < 9 || g_strcmp0(parts[6], "send") != 0 ||
	    !json_object_has_member(server->rooms, parts[5]))
	{
		th_rooms_put_handler(mock, msg, request, server->th);
		return;
	}
	server->sends_tried++;
	if (server->sends_down)
	{
		th_respond(msg, 502, "{}");
		return;
	}
	sender = e2_caller_user(server, request);
	event_id = g_strdup_printf("$ev%u", ++server->next_event);
	event = json_object_new();
	json_object_set_string_member(event, "event_id", event_id);
	json_object_set_string_member(event, "type", parts[7]);
	json_object_set_string_member(event, "sender", sender);
	json_object_set_int_member(event, "origin_server_ts", g_get_real_time() / 1000);
	json_object_set_object_member(event, "content", e2_parse(request->body));
	{
		JsonObject *unsigned_ = json_object_new();

		json_object_set_string_member(unsigned_, "transaction_id", parts[8]);
		json_object_set_object_member(event, "x-txn", unsigned_);
		json_object_set_string_member(event, "x-device", e2_caller(server, request));
	}
	json_array_add_object_element(e2_array(e2_child(server->rooms, parts[5]), "events"), event);
	reply = g_strdup_printf("{\"event_id\":\"%s\"}", event_id);
	th_respond(msg, 200, reply);
	e2_kick(server);
}

/*
 * e2_messages:
 *
 * GET /rooms/{room}/messages?dir=b&from=b<index>&limit=n: the events
 * before <index>, newest first, and "end" for the page before them
 * (none at the start of the room).  Only backwards, only the tokens the
 * limited sync above hands out.
 */
static void
e2_messages(
	E2Server          *server,
	SoupServerMessage *msg,
	const MockRequest *request,
	const gchar       *room_id
){
	g_autoptr(GHashTable) query = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonArray *events;
	JsonArray *chunk;
	const gchar *from;
	const gchar *limit_str;
	guint64 index;
	guint64 limit;
	guint start;
	guint i;

	query = request->query != NULL ? soup_form_decode(request->query) : NULL;
	from = query != NULL ? g_hash_table_lookup(query, "from") : NULL;
	limit_str = query != NULL ? g_hash_table_lookup(query, "limit") : NULL;
	if (query == NULL || g_strcmp0(g_hash_table_lookup(query, "dir"), "b") != 0 || from == NULL ||
	    from[0] != 'b' || !g_ascii_string_to_unsigned(from + 1, 10, 0, G_MAXUINT, &index, NULL))
	{
		th_respond(msg, 400, "{\"errcode\":\"M_INVALID_PARAM\",\"error\":\"bad pagination\"}");
		return;
	}
	if (limit_str == NULL || !g_ascii_string_to_unsigned(limit_str, 10, 1, 1000, &limit, NULL))
		limit = 10;
	events = e2_array(e2_child(server->rooms, room_id), "events");
	index = MIN(index, (guint64)json_array_get_length(events));
	start = (guint)(index > limit ? index - limit : 0);
	reply = json_object_new();
	chunk = json_array_new();
	for (i = (guint)index; i > start; i--)
	{
		JsonObject *event = e2_copy(json_array_get_object_element(events, i - 1));

		if (json_object_has_member(event, "x-txn"))
			json_object_remove_member(event, "x-txn");
		if (json_object_has_member(event, "x-device"))
			json_object_remove_member(event, "x-device");
		json_array_add_object_element(chunk, event);
	}
	json_object_set_string_member(reply, "start", from);
	if (start > 0)
	{
		g_autofree gchar *end = g_strdup_printf("b%u", start);

		json_object_set_string_member(reply, "end", end);
	}
	json_object_set_array_member(reply, "chunk", chunk);
	e2_reply(msg, 200, reply);
}

static void
h_rooms_get(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_auto(GStrv) parts = NULL;
	g_autoptr(JsonObject) reply = NULL;
	JsonArray *chunk;
	JsonArray *members;
	guint i;

	server = user_data;
	parts = g_strsplit(request->path, "/", -1);
	if (server->context_event != NULL && g_strv_length(parts) == 8 && g_strcmp0(parts[6], "context") == 0)
	{
		reply = json_object_new();
		json_object_set_object_member(reply, "event", json_object_ref(server->context_event));
		e2_reply(msg, 200, reply);
		return;
	}
	if (g_strv_length(parts) >= 7 && g_strcmp0(parts[6], "messages") == 0 &&
	    json_object_has_member(server->rooms, parts[5]))
	{
		e2_messages(server, msg, request, parts[5]);
		return;
	}
	if (g_strv_length(parts) < 7 || g_strcmp0(parts[6], "members") != 0 ||
	    !json_object_has_member(server->rooms, parts[5]))
	{
		th_rooms_get_handler(mock, msg, request, server->th);
		return;
	}
	members = e2_array(e2_child(server->rooms, parts[5]), "members");
	reply = json_object_new();
	chunk = json_array_new();
	for (i = 0; i < json_array_get_length(members); i++)
	{
		JsonObject *event = json_object_new();
		JsonObject *content = json_object_new();

		json_object_set_string_member(event, "type", "m.room.member");
		json_object_set_string_member(event, "state_key", json_array_get_string_element(members, i));
		json_object_set_string_member(event, "sender", json_array_get_string_element(members, i));
		json_object_set_string_member(event, "event_id", "$member");
		json_object_set_int_member(event, "origin_server_ts", 2);
		json_object_set_string_member(content, "membership", "join");
		json_object_set_object_member(event, "content", content);
		json_array_add_object_element(chunk, event);
	}
	json_object_set_array_member(reply, "chunk", chunk);
	e2_reply(msg, 200, reply);
}

static void
h_backup_version(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *version = NULL;
	g_autofree gchar *reply = NULL;

	server = user_data;
	if (strcmp(request->method, "GET") == 0)
	{
		if (server->backup == NULL)
			th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no backup\"}");
		else
			e2_reply(msg, 200, server->backup);
		return;
	}
	if (server->refuse_backup)
	{
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"no backups today\"}");
		return;
	}
	body = e2_parse(request->body);
	version = g_strdup_printf("%u", ++server->next_backup);
	g_clear_pointer(&server->backup, json_object_unref);
	server->backup = e2_copy(body);
	json_object_set_string_member(server->backup, "version", version);
	g_clear_pointer(&server->backup_keys, json_object_unref);
	server->backup_keys = json_object_new();
	reply = g_strdup_printf("{\"version\":\"%s\"}", version);
	th_respond(msg, 200, reply);
}

/* GET /room_keys/keys/{roomId}/{sessionId}: one backed-up session (room
 * ids hold no '/'; the rest of the path is the session id). */
static void
h_backup_session(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server = user_data;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *room = NULL;
	const gchar *rest;
	const gchar *slash;
	JsonObject *rooms;
	JsonObject *sessions;

	(void)mock;
	if (server->backup == NULL)
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no backup\"}");
		return;
	}
	expected = g_strconcat("version=", json_object_get_string_member(server->backup, "version"), NULL);
	if (g_strcmp0(request->query, expected) != 0)
	{
		th_respond(msg, 403, "{\"errcode\":\"M_WRONG_ROOM_KEYS_VERSION\",\"error\":\"wrong version\"}");
		return;
	}
	rest = request->path + strlen("/_matrix/client/v3/room_keys/keys/");
	slash = strchr(rest, '/');
	room = slash != NULL ? g_strndup(rest, (gsize)(slash - rest)) : NULL;
	rooms = server->backup_keys != NULL && json_object_has_member(server->backup_keys, "rooms")
	        ? json_object_get_object_member(server->backup_keys, "rooms") : NULL;
	sessions = rooms != NULL && room != NULL && json_object_has_member(rooms, room)
	           ? json_object_get_object_member(json_object_get_object_member(rooms, room), "sessions") : NULL;
	if (sessions == NULL || !json_object_has_member(sessions, slash + 1))
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no such session\"}");
		return;
	}
	e2_reply(msg, 200, json_object_get_object_member(sessions, slash + 1));
}

static void
h_backup_keys(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autoptr(JsonObject) body = NULL;
	g_autofree gchar *expected = NULL;
	JsonObject *rooms;
	GList *ids;
	GList *l;

	server = user_data;
	if (server->backup == NULL)
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no backup\"}");
		return;
	}
	expected = g_strconcat("version=", json_object_get_string_member(server->backup, "version"), NULL);
	if (g_strcmp0(request->query, expected) != 0)
	{
		th_respond(msg, 403, "{\"errcode\":\"M_WRONG_ROOM_KEYS_VERSION\",\"error\":\"wrong version\"}");
		return;
	}
	if (strcmp(request->method, "GET") == 0)
	{
		e2_reply(msg, 200, server->backup_keys);
		return;
	}
	body = e2_parse(request->body);
	rooms = e2_child(body, "rooms");
	ids = json_object_get_members(rooms);
	for (l = ids; l != NULL; l = l->next)
	{
		JsonObject *sessions = json_object_get_object_member(json_object_get_object_member(rooms, l->data), "sessions");
		JsonObject *stored = e2_child(e2_child(e2_child(server->backup_keys, "rooms"), l->data), "sessions");
		GList *s = json_object_get_members(sessions);
		GList *sl;

		for (sl = s; sl != NULL; sl = sl->next)
			json_object_set_object_member(stored, sl->data,
			                              e2_copy(json_object_get_object_member(sessions, sl->data)));
		g_list_free(s);
	}
	g_list_free(ids);
	th_respond(msg, 200, "{\"etag\":\"1\",\"count\":1}");
}

/* POST /upload: kept by id, so downloads can serve it back. */
static void
h_upload(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	g_autofree gchar *id = NULL;
	g_autofree gchar *reply = NULL;
	GBytes *bytes;

	server = user_data;
	bytes = soup_message_body_flatten(soup_server_message_get_request_body(msg));
	g_clear_pointer(&server->th->last_upload, g_bytes_unref);
	server->th->last_upload = g_bytes_ref(bytes);
	server->th->uploads++;
	id = g_strdup_printf("media%u", ++server->next_media);
	g_hash_table_replace(server->media, g_strdup(id), bytes);
	reply = g_strdup_printf("{\"content_uri\":\"mxc://mock.test/%s\"}", id);
	th_respond(msg, 200, reply);
}

static void
h_download(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	const gchar *slash;
	GBytes *bytes;

	server = user_data;
	slash = strrchr(request->path, '/');
	bytes = (slash != NULL) ? g_hash_table_lookup(server->media, slash + 1) : NULL;
	if (bytes == NULL)
	{
		th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no media\"}");
		return;
	}
	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, "application/octet-stream", SOUP_MEMORY_COPY,
	                                 g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));
}

/* ── sync ────────────────────────────────────────────────────────────── */

/*
 * e2_build:
 *
 * The sync batch for @token: room timelines past its cursor, the to-device
 * inbox (unless held), device list changes, account data, key counts.
 * NULL when there is nothing and @force is FALSE.
 */
static gchar *
e2_build(
	E2Server    *server,
	const gchar *token,
	gboolean     force
){
	g_autoptr(JsonObject) response = NULL;
	const gchar *pair;
	g_autofree gchar *user = NULL;
	JsonObject *lists;
	JsonObject *counts;
	JsonObject *join;
	JsonArray *changed;
	JsonArray *fallback;
	JsonArray *to_device;
	JsonArray *ad_events;
	GList *rooms;
	GList *l;
	gboolean any;
	gboolean initial;

	pair = g_hash_table_lookup(server->tokens, token);
	if (pair == NULL)
		return NULL;
	user = g_strndup(pair, strchr(pair, '|') - pair);
	response = json_object_new();
	json_object_set_string_member(response, "next_batch", "s1");
	initial = !g_hash_table_contains(server->first, token);
	any = initial;
	g_hash_table_add(server->first, g_strdup(token));

	/* to-device */
	to_device = json_array_new();
	if (!server->hold_to_device && json_object_has_member(server->inbox, pair))
	{
		JsonArray *events = json_object_get_array_member(server->inbox, pair);
		guint i;

		for (i = 0; i < json_array_get_length(events); i++)
			json_array_add_object_element(to_device, e2_copy(json_array_get_object_element(events, i)));
		any = any || json_array_get_length(events) > 0;
		json_object_remove_member(server->inbox, pair);
	}
	json_object_set_array_member(e2_child(response, "to_device"), "events", to_device);

	/* device lists */
	lists = json_object_new();
	changed = json_array_new();
	if (json_object_has_member(server->changed, pair))
	{
		GList *users = json_object_get_members(json_object_get_object_member(server->changed, pair));
		GList *u;

		for (u = users; u != NULL; u = u->next)
			json_array_add_string_element(changed, u->data);
		any = any || users != NULL;
		g_list_free(users);
		json_object_remove_member(server->changed, pair);
	}
	json_object_set_array_member(lists, "changed", changed);
	json_object_set_object_member(response, "device_lists", lists);

	/* account data */
	ad_events = json_array_new();
	/* the first sync of a device carries all global account data */
	if (json_object_has_member(server->ad_pending, pair) || initial)
	{
		JsonObject *mine = e2_child(server->account_data, user);
		GList *types = json_object_get_members(mine);
		GList *t;

		for (t = types; t != NULL; t = t->next)
		{
			JsonObject *event = json_object_new();

			json_object_set_string_member(event, "type", t->data);
			json_object_set_object_member(event, "content", e2_copy(json_object_get_object_member(mine, t->data)));
			json_array_add_object_element(ad_events, event);
		}
		any = any || types != NULL;
		g_list_free(types);
		json_object_remove_member(server->ad_pending, pair);
	}
	json_object_set_array_member(e2_child(response, "account_data"), "events", ad_events);

	/* key counts */
	counts = json_object_new();
	json_object_set_int_member(counts, "signed_curve25519", json_object_has_member(server->otks, pair)
	                           ? json_object_get_size(json_object_get_object_member(server->otks, pair)) : 0);
	json_object_set_object_member(response, "device_one_time_keys_count", counts);
	fallback = json_array_new();
	if (json_object_has_member(server->fallbacks, pair))
		json_array_add_string_element(fallback, "signed_curve25519");
	json_object_set_array_member(response, "device_unused_fallback_key_types", fallback);

	/* rooms */
	join = json_object_new();
	rooms = json_object_get_members(server->rooms);
	for (l = rooms; l != NULL; l = l->next)
	{
		JsonObject *room = json_object_get_object_member(server->rooms, l->data);
		JsonArray *members = e2_array(room, "members");
		JsonArray *events = e2_array(room, "events");
		g_autofree gchar *cursor_key = g_strconcat(pair, "|", (const gchar *)l->data, NULL);
		JsonArray *out;
		JsonArray *state_out;
		JsonObject *entry;
		JsonObject *timeline;
		gboolean member;
		gint64 from;
		guint start;
		guint i;

		member = FALSE;
		for (i = 0; i < json_array_get_length(members); i++)
			if (g_strcmp0(json_array_get_string_element(members, i), user) == 0)
				member = TRUE;
		if (!member)
			continue;
		from = json_object_has_member(server->cursors, cursor_key) ? json_object_get_int_member(server->cursors,
		                                                                                         cursor_key) : 0;
		if ((guint)from >= json_array_get_length(events))
			continue;
		/* more than the limit: a limited batch of the newest, the state of
		 * what it skips, and a token for /messages ("b<index>") */
		start = (guint)from;
		state_out = NULL;
		if (server->timeline_limit > 0 && json_array_get_length(events) - start > server->timeline_limit)
		{
			start = json_array_get_length(events) - server->timeline_limit;
			state_out = json_array_new();
			for (i = (guint)from; i < start; i++)
				if (json_object_has_member(json_array_get_object_element(events, i), "state_key"))
					json_array_add_object_element(state_out, e2_copy(json_array_get_object_element(events, i)));
		}
		out = json_array_new();
		for (i = start; i < json_array_get_length(events); i++)
		{
			JsonObject *event = e2_copy(json_array_get_object_element(events, i));

			/* the sender's own copy carries its transaction id */
			if (json_object_has_member(event, "x-txn"))
			{
				if (g_strcmp0(json_object_get_string_member_with_default(event, "x-device", ""), pair) == 0)
					json_object_set_object_member(event, "unsigned",
					                              e2_copy(json_object_get_object_member(event, "x-txn")));
				json_object_remove_member(event, "x-txn");
				json_object_remove_member(event, "x-device");
			}
			json_array_add_object_element(out, event);
		}
		json_object_set_int_member(server->cursors, cursor_key, json_array_get_length(events));
		entry = json_object_new();
		timeline = json_object_new();
		json_object_set_array_member(timeline, "events", out);
		json_object_set_boolean_member(timeline, "limited", state_out != NULL);
		if (state_out != NULL)
		{
			g_autofree gchar *batch = g_strdup_printf("b%u", start);
			JsonObject *state = json_object_new();

			json_object_set_string_member(timeline, "prev_batch", batch);
			json_object_set_array_member(state, "events", state_out);
			json_object_set_object_member(entry, "state", state);
		}
		json_object_set_object_member(entry, "timeline", timeline);
		if (server->lazy_members)
			json_object_set_int_member(e2_child(entry, "summary"), "m.joined_member_count",
			                           json_array_get_length(members));
		json_object_set_object_member(join, l->data, entry);
		any = TRUE;
	}
	g_list_free(rooms);
	json_object_set_object_member(e2_child(response, "rooms"), "join", join);
	if (!any && !force)
		return NULL;
	return e2_text(response);
}

static void
e2_poll_free(
	gpointer data
){
	E2Poll *poll = data;

	if (poll->timeout_id != 0)
		g_source_remove(poll->timeout_id);
	g_clear_object(&poll->msg);
	g_free(poll->token);
	g_free(poll);
}

static void
e2_answer(
	E2Poll      *poll,
	const gchar *body
){
	SoupServerMessage *msg;

	msg = g_steal_pointer(&poll->msg);
	th_respond(msg, 200, body);
	soup_server_message_unpause(msg);
	g_object_unref(msg);
	g_ptr_array_remove(poll->server->polls, poll);
}

static gboolean
e2_poll_timeout(
	gpointer user_data
){
	E2Poll *poll = user_data;
	g_autofree gchar *body = NULL;

	poll->timeout_id = 0;
	body = e2_build(poll->server, poll->token, TRUE);
	e2_answer(poll, body);
	return G_SOURCE_REMOVE;
}

/* Answers held polls that now have something to deliver. */
static void
e2_kick(
	E2Server *server
){
	guint i;

	for (i = server->polls->len; i > 0; i--)
	{
		E2Poll *poll = server->polls->pdata[i - 1];
		g_autofree gchar *body = e2_build(server, poll->token, FALSE);

		if (body != NULL)
			e2_answer(poll, body);
	}
}

static void
on_poll_finished(
	SoupServerMessage *msg,
	gpointer           user_data
){
	E2Server *server = user_data;
	guint i;

	for (i = 0; i < server->polls->len; i++)
	{
		E2Poll *poll = server->polls->pdata[i];

		if (poll->msg == msg)
		{
			g_ptr_array_remove_index(server->polls, i);
			return;
		}
	}
}

static void
h_sync(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server;
	const gchar *token;
	g_autofree gchar *body = NULL;
	E2Poll *poll;

	server = user_data;
	token = th_token_of(request);
	if (token == NULL || !g_hash_table_contains(server->tokens, token))
	{
		th_respond(msg, 401, "{\"errcode\":\"M_UNKNOWN_TOKEN\",\"error\":\"no\"}");
		return;
	}
	th_queue(server->th, token)->requests++;
	body = e2_build(server, token, FALSE);
	if (body != NULL)
	{
		th_respond(msg, 200, body);
		return;
	}
	soup_server_message_pause(msg);
	poll = g_new0(E2Poll, 1);
	poll->server = server;
	poll->token = g_strdup(token);
	poll->msg = g_object_ref(msg);
	poll->timeout_id = g_timeout_add(E2_POLL_MS, e2_poll_timeout, poll);
	g_signal_connect(msg, "finished", G_CALLBACK(on_poll_finished), server);
	g_ptr_array_add(server->polls, poll);
}

/* ── lifecycle ───────────────────────────────────────────────────────── */

G_GNUC_UNUSED static E2Server *
e2_server_new(void)
{
	E2Server *server;
	MockHomeserver *mock;

	server = g_new0(E2Server, 1);
	server->th = th_server_new(FALSE);
	mock = server->th->mock;
	server->tokens = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	server->first = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	server->device_keys = json_object_new();
	server->device_names = json_object_new();
	server->otks = json_object_new();
	server->fallbacks = json_object_new();
	server->xsign = json_object_new();
	server->inbox = json_object_new();
	server->changed = json_object_new();
	server->rooms = json_object_new();
	server->cursors = json_object_new();
	server->account_data = json_object_new();
	server->ad_pending = json_object_new();
	server->dehydrated = json_object_new();
	server->media = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_bytes_unref);
	server->polls = g_ptr_array_new_with_free_func(e2_poll_free);

	/* the same paths as ThServer's routes replace their handlers */
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/login", h_login, server);
	mock_homeserver_add_handler(mock, "GET", TH_SYNC_PATH, h_sync, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/keys/upload", h_keys_upload, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/keys/query", h_keys_query, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/keys/claim", h_keys_claim, server);
	mock_homeserver_add_handler(mock, "PUT", "/_matrix/client/v3/sendToDevice/*", h_send_to_device, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/keys/device_signing/upload", h_device_signing,
	                            server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/keys/signatures/upload", h_signatures_upload,
	                            server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/user/*", h_user, server);
	mock_homeserver_add_handler(mock, "PUT", "/_matrix/client/v3/user/*", h_user, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/user/*", h_user, server);
	mock_homeserver_add_handler(mock, "PUT", "/_matrix/client/v3/rooms/*", h_rooms_put, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/rooms/*", h_rooms_get, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/room_keys/version", h_backup_version, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/room_keys/version", h_backup_version, server);
	mock_homeserver_add_handler(mock, "PUT", "/_matrix/client/v3/room_keys/keys", h_backup_keys, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/room_keys/keys", h_backup_keys, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/room_keys/keys/*", h_backup_session, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v3/devices", h_devices, server);
	mock_homeserver_add_handler(mock, "PUT", "/_matrix/client/v3/devices/*", h_devices, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/client/v3/delete_devices", h_delete_devices, server);
	mock_homeserver_add_handler(mock, "POST", "/_matrix/media/v3/upload", h_upload, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/client/v1/media/download/*", h_download, server);
	mock_homeserver_add_handler(mock, "GET", "/_matrix/media/v3/download/*", h_download, server);
	mock_homeserver_add_handler(mock, "PUT", E2_DEHYDRATED_PATH, h_dehydrated, server);
	mock_homeserver_add_handler(mock, "GET", E2_DEHYDRATED_PATH, h_dehydrated, server);
	mock_homeserver_add_handler(mock, "DELETE", E2_DEHYDRATED_PATH, h_dehydrated, server);
	mock_homeserver_add_handler(mock, "GET", E2_DEHYDRATED_PATH "/*", h_dehydrated_events, server);
	return server;
}

G_GNUC_UNUSED static void
e2_server_free(
	E2Server *server
){
	while (server->polls->len > 0)
		e2_answer(server->polls->pdata[server->polls->len - 1], "{\"next_batch\":\"end\"}");
	th_server_free(server->th);
	g_ptr_array_unref(server->polls);
	g_hash_table_unref(server->tokens);
	g_hash_table_unref(server->first);
	g_hash_table_unref(server->media);
	json_object_unref(server->device_keys);
	json_object_unref(server->device_names);
	json_object_unref(server->otks);
	json_object_unref(server->fallbacks);
	json_object_unref(server->xsign);
	json_object_unref(server->inbox);
	json_object_unref(server->changed);
	json_object_unref(server->rooms);
	json_object_unref(server->cursors);
	json_object_unref(server->account_data);
	json_object_unref(server->ad_pending);
	json_object_unref(server->dehydrated);
	g_clear_pointer(&server->context_event, json_object_unref);
	g_clear_pointer(&server->backup, json_object_unref);
	g_clear_pointer(&server->backup_keys, json_object_unref);
	g_free(server);
}

/* An encrypted room with @members, all joined. */
G_GNUC_UNUSED static void
e2_create_room(
	E2Server            *server,
	const gchar         *room_id,
	const gchar * const *members
){
	JsonObject *room;
	JsonArray *list;
	JsonArray *events;
	JsonObject *event;
	JsonObject *content;
	guint i;

	room = e2_child(server->rooms, room_id);
	list = e2_array(room, "members");
	events = e2_array(room, "events");
	event = json_object_new();
	json_object_set_string_member(event, "type", "m.room.create");
	json_object_set_string_member(event, "state_key", "");
	json_object_set_string_member(event, "event_id", "$create");
	json_object_set_string_member(event, "sender", members[0]);
	json_object_set_int_member(event, "origin_server_ts", 1);
	content = json_object_new();
	json_object_set_string_member(content, "room_version", "11");
	json_object_set_object_member(event, "content", content);
	json_array_add_object_element(events, event);
	for (i = 0; members[i] != NULL; i++)
	{
		g_autofree gchar *id = g_strdup_printf("$join%u", i);

		json_array_add_string_element(list, members[i]);
		event = json_object_new();
		json_object_set_string_member(event, "type", "m.room.member");
		json_object_set_string_member(event, "state_key", members[i]);
		json_object_set_string_member(event, "event_id", id);
		json_object_set_string_member(event, "sender", members[i]);
		json_object_set_int_member(event, "origin_server_ts", 2);
		content = json_object_new();
		json_object_set_string_member(content, "membership", "join");
		json_object_set_object_member(event, "content", content);
		json_array_add_object_element(events, event);
	}
	event = json_object_new();
	json_object_set_string_member(event, "type", "m.room.encryption");
	json_object_set_string_member(event, "state_key", "");
	json_object_set_string_member(event, "event_id", "$enc");
	json_object_set_string_member(event, "sender", members[0]);
	json_object_set_int_member(event, "origin_server_ts", 3);
	content = json_object_new();
	json_object_set_string_member(content, "algorithm", "m.megolm.v1.aes-sha2");
	json_object_set_object_member(event, "content", content);
	json_array_add_object_element(events, event);
	e2_kick(server);
}

/* One verification step to @to's session, without encryption, as Element
 * sends them (and as a homeserver could make one up). */
G_GNUC_UNUSED static void
e2_send_plain_verification(
	E2Server    *server,
	const gchar *from,
	const gchar *from_device,
	const gchar *to,
	const gchar *to_device,
	const gchar *flow,
	gboolean     start
){
	g_autofree gchar *pair = e2_pair(to, to_device);
	g_autofree gchar *text = NULL;
	JsonObject *event;

	if (start)
		text = g_strdup_printf("{\"type\":\"m.key.verification.start\",\"sender\":\"%s\",\"content\":{"
		                       "\"from_device\":\"%s\",\"transaction_id\":\"%s\",\"method\":\"m.sas.v1\","
		                       "\"key_agreement_protocols\":[\"curve25519-hkdf-sha256\"],\"hashes\":[\"sha256\"],"
		                       "\"message_authentication_codes\":[\"hkdf-hmac-sha256.v2\"],"
		                       "\"short_authentication_string\":[\"decimal\",\"emoji\"]}}", from, from_device, flow);
	else
		text = g_strdup_printf("{\"type\":\"m.key.verification.request\",\"sender\":\"%s\",\"content\":{"
		                       "\"from_device\":\"%s\",\"transaction_id\":\"%s\",\"methods\":[\"m.sas.v1\"],"
		                       "\"timestamp\":%" G_GINT64_FORMAT "}}", from, from_device, flow,
		                       g_get_real_time() / 1000);
	event = e2_parse(text);
	g_assert_nonnull(event);
	json_array_add_object_element(e2_array(server->inbox, pair), event);
	e2_kick(server);
}

/* Releases to-device messages held with hold_to_device. */
G_GNUC_UNUSED static void
e2_release_to_device(
	E2Server *server
){
	server->hold_to_device = FALSE;
	e2_kick(server);
}

#endif /* LATTICE_TEST_E2EE_H */
