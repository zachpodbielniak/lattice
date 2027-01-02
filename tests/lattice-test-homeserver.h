/* lattice-test-homeserver.h - a scripted Matrix homeserver for account and bridge tests
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Builds on matrix-glib's in-process mock (tests/mock-homeserver.c in
 * deps/matrix-glib, a SoupServer on 127.0.0.1): the routes a lattice
 * account touches are pre-scripted, /sync is a long poll the test feeds
 * batch by batch, and every request is recorded for assertions.  Nothing
 * leaves the loopback interface.
 *
 * Users: alice (password "correct horse") and bob (password "battery
 * staple"), on server name "mock.test".  Their access tokens are distinct
 * marker strings, so a test can search every file lattice wrote for them.
 */

#ifndef LATTICE_TEST_HOMESERVER_H
#define LATTICE_TEST_HOMESERVER_H

#include <lattice.h>
#include "lattice-test-time.h"
#include "mock-homeserver.c"

#include <string.h>

#define TH_ALICE         "@alice:mock.test"
#define TH_BOB           "@bob:mock.test"
#define TH_ALICE_TOKEN   "syt_alice_SECRETTOKEN_7f3a9c"
#define TH_BOB_TOKEN     "syt_bob_SECRETTOKEN_42d1e8"
#define TH_SSO_TOKEN     "sso_login_token_GOOD"
#define TH_SYNC_PATH     "/_matrix/client/v3/sync"
#define TH_WAIT_US       (lattice_test_patience(20))

typedef struct
{
	GQueue             bodies;     /* gchar*: batches not served yet */
	SoupServerMessage *pending;    /* a long poll waiting for a batch */
	guint              requests;
	guint              served;
	gchar             *last_query;
} ThSyncQueue;

/* The daemon behind a test's accounts, and the test as its client. */
typedef struct
{
	LatticeApp          *app;
	LatticeDaemon       *daemon;
	LatticeDaemonClient *client;
	gpointer             manager;   /* whose client it is: weak, another manager may get its address */
} ThDaemon;

typedef struct
{
	MockHomeserver *mock;
	GHashTable     *sync;          /* access token -> ThSyncQueue */
	guint           next_event;
	gchar          *oidc_device;   /* the device id the OIDC request asked for */
	gboolean        oidc;          /* publish OAuth 2.0 metadata */
	gchar          *messages_body; /* /messages answer (back-pagination) */
	GPtrArray      *history;       /* or: a room's whole history (event JSON, oldest first), in pages */
	guint           fail_messages; /* answer this many /messages with 403 */
	gboolean        hold_messages; /* keep the next /messages answer back (th_release_messages()) */
	SoupServerMessage *held_messages; /* that request, paused */
	gchar          *held_body;     /* its answer */
	gchar          *members_body;  /* /members answer (the full member list) */
	gchar          *context_body;  /* /context/{event} answer (one message fetched) */
	guint           fail_sends;    /* answer this many sends with 403 */
	guint           fail_read_markers; /* answer this many read markers with 403 */
	GBytes         *last_upload;   /* the raw body of the last upload */
	gchar          *versions_body; /* /versions answer, or NULL for the default */
	guint           uploads;
	guint           fail_uploads;  /* answer this many uploads with 403 */
	gboolean        number_uploads; /* up1, up2, ... instead of up1 for all */
	gchar          *expired_token; /* sync with this token answers a soft logout */
	gboolean        hold_sends;    /* keep the next send's answer back (th_release_send()) */
	SoupServerMessage *held_send;  /* that send, paused */
	gboolean        hold_posts;    /* keep the next POST /rooms/... back, then refuse it (th_release_post()) */
	SoupServerMessage *held_post;  /* that request, paused, answered 403 */
	guint           fail_account_data; /* answer this many account data writes with 403 */
	const gchar    *refuse_account_data; /* answer writes of this type with 403 */
	gboolean        hold_account_data; /* keep the next one's answer back (th_release_account_data()) */
	SoupServerMessage *held_account_data; /* that write, paused */
	GPtrArray      *delayed;       /* MSC4140: delay ids the server holds */
	gboolean                    delayed_down;    /* MSC4140: cancel and send now are answered 500 */
	GPtrArray      *daemons;       /* LATTICE_TEST_DAEMON: ThDaemon, one per account store */
} ThServer;

/* Spins the default context until @cond holds, failing after TH_WAIT_US. */
#define TH_WAIT_UNTIL(cond) \
	G_STMT_START { \
		gint64 th_deadline_ = g_get_monotonic_time() + TH_WAIT_US; \
		while (!(cond)) \
		{ \
			if (!g_main_context_iteration(NULL, FALSE)) \
				g_usleep(500); \
			g_assert_cmpint(g_get_monotonic_time(), <, th_deadline_); \
		} \
	} G_STMT_END

/* Spins for @ms milliseconds (to show that something does NOT happen). */
G_GNUC_UNUSED static void
th_spin(
	guint ms
){
	gint64 until;

	/* through a daemon everything takes one more turn of the loop */
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
		ms *= 3;
	until = g_get_monotonic_time() + (gint64)ms * 1000;
	while (g_get_monotonic_time() < until)
	{
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
}

/* Through a daemon what the test's accounts just did or learnt shows a
 * moment later in it; without one this does nothing. */
G_GNUC_UNUSED static void
th_catch_up(void)
{
	if (g_getenv("LATTICE_TEST_DAEMON") != NULL)
		th_spin(50);
}

/* @account's @room_id with its details known. */
G_GNUC_UNUSED static LatticeRoom *
th_room(
	LatticeAccount *account,
	const gchar    *room_id
){
	LatticeRoom *room = lattice_account_get_room(account, room_id);

	if (room != NULL)
		TH_WAIT_UNTIL(lattice_room_get_ready(room));
	return room;
}

/* Through a daemon a model is handed out empty and fills a moment later.
 * What the tests look at right away is asked for here, before they do. */
G_GNUC_UNUSED static void
th_settle(
	LatticeAccount *account
){
	g_autoptr(GListModel) rooms = NULL;
	guint i;

	if (g_getenv("LATTICE_TEST_DAEMON") == NULL)
		return;
	th_spin(60);
	rooms = lattice_room_list_model_list_rooms(lattice_account_get_rooms(account));
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);
		const gchar *room_id = lattice_room_list_item_get_room_id(item);

		(void)lattice_account_get_timeline(account, room_id);
		(void)lattice_account_get_members(account, room_id);
		(void)lattice_account_get_threads(account, room_id);
		(void)lattice_account_get_live_locations(account, room_id);
		(void)lattice_account_get_call(account, room_id);
		(void)lattice_account_get_emote_packs(account, room_id);
		(void)th_room(account, room_id);
	}
	(void)lattice_account_get_emote_packs(account, NULL);
	th_spin(60);
}

static void
th_sync_queue_free(
	gpointer data
){
	ThSyncQueue *q;

	q = data;
	g_queue_clear_full(&q->bodies, g_free);
	if (q->pending != NULL)
		g_object_unref(q->pending);
	g_free(q->last_query);
	g_free(q);
}

static void
th_respond(
	SoupServerMessage *msg,
	guint              status,
	const gchar       *body
){
	soup_server_message_set_status(msg, status, NULL);
	if (body != NULL)
		soup_server_message_set_response(msg, "application/json", SOUP_MEMORY_COPY, body, strlen(body));
}

static const gchar *
th_token_of(
	const MockRequest *request
){
	if (request->authorization == NULL || !g_str_has_prefix(request->authorization, "Bearer "))
		return NULL;
	return request->authorization + strlen("Bearer ");
}

static ThSyncQueue *
th_queue(
	ThServer    *th,
	const gchar *token
){
	ThSyncQueue *q;

	q = g_hash_table_lookup(th->sync, token);
	if (q == NULL)
	{
		q = g_new0(ThSyncQueue, 1);
		g_queue_init(&q->bodies);
		g_hash_table_insert(th->sync, g_strdup(token), q);
	}
	return q;
}

static void
th_on_pending_finished(
	SoupServerMessage *msg,
	gpointer           user_data
){
	ThSyncQueue *q;

	q = user_data;
	if (q->pending == msg)
	{
		g_object_unref(q->pending);
		q->pending = NULL;
	}
}

/* Whether the request's query has @name with exactly this value. */
static gboolean
th_query_is(
	const MockRequest *request,
	const gchar       *name,
	const gchar       *value
){
	g_autoptr(GHashTable) query = request->query != NULL ? soup_form_decode(request->query) : NULL;

	return query != NULL && g_strcmp0(g_hash_table_lookup(query, name), value) == 0;
}

/* /sync: the next scripted batch, an empty first batch, or a held poll. */
static void
th_sync_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;
	ThSyncQueue *q;
	const gchar *token;
	gchar *body;

	(void)mock;
	th = user_data;
	token = th_token_of(request);
	if (token == NULL)
	{
		th_respond(msg, 401, "{\"errcode\":\"M_MISSING_TOKEN\",\"error\":\"no token\"}");
		return;
	}
	/* an expired access token: soft logout, the client should refresh */
	if (th->expired_token != NULL && g_strcmp0(token, th->expired_token) == 0)
	{
		th_respond(msg, 401, "{\"errcode\":\"M_UNKNOWN_TOKEN\",\"error\":\"expired\",\"soft_logout\":true}");
		return;
	}
	q = th_queue(th, token);
	q->requests++;
	g_free(q->last_query);
	q->last_query = g_strdup(request->query);
	body = g_queue_pop_head(&q->bodies);
	if (body == NULL && q->served == 0)
		body = g_strdup("{\"next_batch\":\"s0\"}");
	/* asked for an answer at once (after a start, a failure, a wake): as
	 * a server does, "nothing new since then" */
	if (body == NULL && th_query_is(request, "timeout", "0"))
	{
		g_autoptr(GHashTable) query = soup_form_decode(request->query);

		if (g_hash_table_lookup(query, "since") != NULL)
			body = g_strdup_printf("{\"next_batch\":\"%s\"}", (const gchar *)g_hash_table_lookup(query, "since"));
	}
	if (body != NULL)
	{
		q->served++;
		th_respond(msg, 200, body);
		g_free(body);
		return;
	}
	/* hold the long poll until the test pushes a batch */
	soup_server_message_pause(msg);
	q->pending = g_object_ref(msg);
	g_signal_connect(msg, "finished", G_CALLBACK(th_on_pending_finished), q);
}

/*
 * th_push_sync:
 *
 * Queues a batch for @token's account; a held long poll is answered at
 * once.
 */
G_GNUC_UNUSED static void
th_push_sync(
	ThServer    *th,
	const gchar *token,
	const gchar *body
){
	ThSyncQueue *q;

	q = th_queue(th, token);
	if (q->pending != NULL)
	{
		SoupServerMessage *msg;

		msg = q->pending;
		q->pending = NULL;
		g_signal_handlers_disconnect_by_func(msg, th_on_pending_finished, q);
		q->served++;
		th_respond(msg, 200, body);
		soup_server_message_unpause(msg);
		g_object_unref(msg);
		return;
	}
	g_queue_push_tail(&q->bodies, g_strdup(body));
}

/* Whether @token's account has consumed every batch and polls again. */
G_GNUC_UNUSED static gboolean
th_sync_idle(
	ThServer    *th,
	const gchar *token
){
	ThSyncQueue *q;

	q = g_hash_table_lookup(th->sync, token);
	return q != NULL && q->pending != NULL && g_queue_is_empty(&q->bodies);
}

/* GET /versions: th->versions_body when a test set one (unstable features). */
static void
th_versions_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;

	(void)mock;
	(void)request;
	th = user_data;
	th_respond(msg, 200, (th->versions_body != NULL) ? th->versions_body
	                                                 : "{\"versions\":[\"v1.11\",\"v1.12\"]}");
}

/* POST /login: password and token logins for the two users. */
static void
th_login_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *body;
	const gchar *type;
	const gchar *user;
	const gchar *password;
	JsonObject *identifier;

	(void)mock;
	(void)user_data;
	if (!json_parser_load_from_data(parser, request->body, -1, NULL) ||
	    !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
	{
		th_respond(msg, 400, "{\"errcode\":\"M_BAD_JSON\",\"error\":\"bad json\"}");
		return;
	}
	body = json_node_get_object(json_parser_get_root(parser));
	type = json_object_get_string_member_with_default(body, "type", "");
	if (g_strcmp0(type, "m.login.token") == 0)
	{
		if (g_strcmp0(json_object_get_string_member_with_default(body, "token", ""), TH_SSO_TOKEN) == 0)
			th_respond(msg, 200, "{\"user_id\":\"" TH_ALICE "\",\"access_token\":\"" TH_ALICE_TOKEN
			                     "\",\"device_id\":\"ALICESSO\"}");
		else
			th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid login token\"}");
		return;
	}
	identifier = json_object_has_member(body, "identifier") ? json_object_get_object_member(body, "identifier") : NULL;
	user = (identifier != NULL) ? json_object_get_string_member_with_default(identifier, "user", "") : "";
	password = json_object_get_string_member_with_default(body, "password", "");
	if ((g_strcmp0(user, "alice") == 0 || g_strcmp0(user, TH_ALICE) == 0) && g_strcmp0(password, "correct horse") == 0)
		th_respond(msg, 200, "{\"user_id\":\"" TH_ALICE "\",\"access_token\":\"" TH_ALICE_TOKEN
		                     "\",\"device_id\":\"ALICEDEV\"}");
	else if ((g_strcmp0(user, "bob") == 0 || g_strcmp0(user, TH_BOB) == 0) &&
	         g_strcmp0(password, "battery staple") == 0)
		th_respond(msg, 200, "{\"user_id\":\"" TH_BOB "\",\"access_token\":\"" TH_BOB_TOKEN
		                     "\",\"device_id\":\"BOBDEV\"}");
	else
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"Invalid username or password\"}");
}

/* PUT /rooms/.../send/... and /redact/...: a fresh event id. */
static void
th_rooms_put_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;
	g_autofree gchar *body = NULL;

	(void)mock;
	th = user_data;
	if (strstr(request->path, "/typing/") != NULL || strstr(request->path, "/state/") != NULL)
	{
		if (strstr(request->path, "/state/") != NULL)
		{
			body = g_strdup_printf("{\"event_id\":\"$state%u\"}", ++th->next_event);
			th_respond(msg, 200, body);
		}
		else
			th_respond(msg, 200, "{}");
		return;
	}
	if (th->fail_sends > 0 && strstr(request->path, "/send/") != NULL)
	{
		th->fail_sends--;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"You may not post here\"}");
		return;
	}
	/* MSC4140: a delayed send is held, its delay id answered */
	if (strstr(request->path, "/send/") != NULL && request->query != NULL &&
	    strstr(request->query, "org.matrix.msc4140.delay=") != NULL)
	{
		gchar *id = g_strdup_printf("syd_%u", ++th->next_event);

		g_ptr_array_add(th->delayed, id);
		body = g_strdup_printf("{\"delay_id\":\"%s\"}", id);
		th_respond(msg, 200, body);
		return;
	}
	body = g_strdup_printf("{\"event_id\":\"$sent%u\"}", ++th->next_event);
	th_respond(msg, 200, body);
	/* the answer waits (a slow network) while the test pushes the
	 * server's copy through sync first */
	if (th->hold_sends && strstr(request->path, "/send/") != NULL)
	{
		th->hold_sends = FALSE;
		soup_server_message_pause(msg);
		th->held_send = g_object_ref(msg);
	}
}

/* MSC4140: GET /delayed_events lists what is held; POST
 * /delayed_events/{id} with cancel or send lets it go. */
static void
th_delayed_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th = user_data;
	const gchar *prefix = "/_matrix/client/unstable/org.matrix.msc4140/delayed_events/";
	guint i;

	(void)mock;
	if (strcmp(request->method, "GET") == 0)
	{
		GString *out = g_string_new("{\"delayed_events\":[");

		for (i = 0; i < th->delayed->len; i++)
			g_string_append_printf(out, "%s{\"delay_id\":\"%s\"}", i > 0 ? "," : "",
			                       (const gchar *)th->delayed->pdata[i]);
		g_string_append(out, "]}");
		th_respond(msg, 200, out->str);
		g_string_free(out, TRUE);
		return;
	}
	if (th->delayed_down)
	{
		th_respond(msg, 500, "{\"errcode\":\"M_UNKNOWN\",\"error\":\"not now\"}");
		return;
	}
	if (g_str_has_prefix(request->path, prefix))
		for (i = 0; i < th->delayed->len; i++)
			if (strcmp(th->delayed->pdata[i], request->path + strlen(prefix)) == 0)
			{
				g_ptr_array_remove_index(th->delayed, i);
				th_respond(msg, 200, "{}");
				return;
			}
	th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"no such delayed event\"}");
}

/* Lets a send held by hold_sends answer. */
G_GNUC_UNUSED static void
th_release_send(
	ThServer *th
){
	if (th->held_send == NULL)
		return;
	soup_server_message_unpause(th->held_send);
	g_clear_object(&th->held_send);
}

/* Lets the held POST's refusal go. */
static G_GNUC_UNUSED void
th_release_post(
	ThServer *th
){
	if (th->held_post == NULL)
		return;
	soup_server_message_unpause(th->held_post);
	g_clear_object(&th->held_post);
}

/* Lets the held account data write answer. */
static G_GNUC_UNUSED void
th_release_account_data(
	ThServer *th
){
	if (th->held_account_data == NULL)
		return;
	soup_server_message_unpause(th->held_account_data);
	g_clear_object(&th->held_account_data);
}

/* PUT /user/...: tags and account data. */
static void
th_user_put_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th = user_data;
	gboolean ours = strstr(request->path, "/account_data/org.lattice.") != NULL;

	(void)mock;
	if (th->refuse_account_data != NULL && g_str_has_suffix(request->path, th->refuse_account_data))
	{
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not that one\"}");
		return;
	}
	if (ours && th->fail_account_data > 0)
	{
		th->fail_account_data--;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not now\"}");
		return;
	}
	th_respond(msg, 200, "{}");
	if (ours && th->hold_account_data)
	{
		th->hold_account_data = FALSE;
		soup_server_message_pause(msg);
		th->held_account_data = g_object_ref(msg);
	}
}

/* POST /rooms/...: read markers, leave, invite, kick, ban, receipts. */
static void
th_rooms_post_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;

	(void)mock;
	th = user_data;
	/* a slow server that then refuses: the answer waits for the test */
	if (th->hold_posts && !g_str_has_suffix(request->path, "/read_markers") &&
	    !g_str_has_suffix(request->path, "/receipt/m.read") && strstr(request->path, "/receipt/") == NULL)
	{
		th->hold_posts = FALSE;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"too late\"}");
		soup_server_message_pause(msg);
		th->held_post = g_object_ref(msg);
		return;
	}
	if (th->fail_read_markers > 0 && g_str_has_suffix(request->path, "/read_markers"))
	{
		th->fail_read_markers--;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"not now\"}");
		return;
	}
	th_respond(msg, 200, "{}");
}

/*
 * th_history_page:
 *
 * One page of th->history before the token "h<index>", newest first, as
 * GET /messages?dir=b answers: "end" is missing at the room's start.
 */
static gchar *
th_history_page(
	ThServer    *th,
	const gchar *query
){
	g_autoptr(GHashTable) params = g_uri_parse_params(query != NULL ? query : "", -1, "&", G_URI_PARAMS_NONE, NULL);
	const gchar *from = params != NULL ? g_hash_table_lookup(params, "from") : NULL;
	const gchar *limit = params != NULL ? g_hash_table_lookup(params, "limit") : NULL;
	guint at = from != NULL && *from == 'h' ? (guint)g_ascii_strtoull(from + 1, NULL, 10) : 0;
	guint n = limit != NULL ? (guint)g_ascii_strtoull(limit, NULL, 10) : 10;
	GString *body = g_string_new(NULL);
	guint i;

	at = MIN(at, th->history->len);
	g_string_append_printf(body, "{\"start\":\"h%u\",\"chunk\":[", at);
	for (i = 0; i < n && at > 0; i++)
		g_string_append_printf(body, "%s%s", i > 0 ? "," : "", (const gchar *)g_ptr_array_index(th->history, --at));
	g_string_append(body, "]");
	if (at > 0)
		g_string_append_printf(body, ",\"end\":\"h%u\"", at);
	g_string_append(body, "}");
	return g_string_free(body, FALSE);
}

/* Answers the /messages request th->hold_messages kept back. */
G_GNUC_UNUSED static void
th_release_messages(
	ThServer *th
){
	SoupServerMessage *msg = g_steal_pointer(&th->held_messages);

	th->hold_messages = FALSE;
	if (msg == NULL)
		return;
	th_respond(msg, 200, th->held_body);
	soup_server_message_unpause(msg);
	g_object_unref(msg);
	g_clear_pointer(&th->held_body, g_free);
}

/* GET /rooms/.../messages: the history's page or the scripted one, else
 * the start of history. */
static void
th_rooms_get_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;

	(void)mock;
	th = user_data;
	if (g_str_has_suffix(request->path, "/messages") && th->fail_messages > 0)
	{
		th->fail_messages--;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"You may not read\\nthis\\u001b[31m room.\"}");
	}
	else if (g_str_has_suffix(request->path, "/messages") && th->history != NULL)
	{
		g_autofree gchar *page = th_history_page(th, request->query);

		if (th->hold_messages && th->held_messages == NULL)
		{
			th->held_messages = g_object_ref(msg);
			th->held_body = g_steal_pointer(&page);
			soup_server_message_pause(msg);
			return;
		}
		th_respond(msg, 200, page);
	}
	else if (g_str_has_suffix(request->path, "/messages") && th->messages_body != NULL)
		th_respond(msg, 200, th->messages_body);
	else if (g_str_has_suffix(request->path, "/members") && th->members_body != NULL)
		th_respond(msg, 200, th->members_body);
	else if (strstr(request->path, "/context/") != NULL)
	{
		if (th->context_body != NULL)
			th_respond(msg, 200, th->context_body);
		else
			th_respond(msg, 404, "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"Event not found.\"}");
	}
	else
		th_respond(msg, 200, "{\"chunk\":[],\"start\":\"t0\"}");
}

/* POST /upload: keeps the raw body (MockRequest's copy stops at a NUL). */
static void
th_upload_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;
	g_autofree gchar *answer = NULL;

	(void)mock;
	(void)request;
	th = user_data;
	if (th->fail_uploads > 0)
	{
		th->fail_uploads--;
		th_respond(msg, 403, "{\"errcode\":\"M_FORBIDDEN\",\"error\":\"no uploads now\"}");
		return;
	}
	g_clear_pointer(&th->last_upload, g_bytes_unref);
	th->last_upload = soup_message_body_flatten(soup_server_message_get_request_body(msg));
	th->uploads++;
	answer = g_strdup_printf("{\"content_uri\":\"mxc://mock.test/up%u\"}", th->number_uploads ? th->uploads : 1);
	th_respond(msg, 200, answer);
}

static void
th_whoami_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	ThServer *th;
	g_autofree gchar *body = NULL;

	(void)mock;
	th = user_data;
	if (g_strcmp0(request->authorization, "Bearer oidc_access_TOKEN") != 0)
	{
		th_respond(msg, 401, "{\"errcode\":\"M_UNKNOWN_TOKEN\",\"error\":\"no\"}");
		return;
	}
	body = g_strdup_printf("{\"user_id\":\"" TH_ALICE "\",\"device_id\":\"%s\"}",
	                       th->oidc_device != NULL ? th->oidc_device : "NONE");
	th_respond(msg, 200, body);
}

static void
th_oidc_token_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	g_autoptr(GHashTable) form = NULL;

	(void)mock;
	(void)user_data;
	form = g_uri_parse_params(request->body, -1, "&", G_URI_PARAMS_WWW_FORM, NULL);
	/* the refresh_token grant: a new access token (and a rotated refresh token) */
	if (form != NULL && g_strcmp0(g_hash_table_lookup(form, "grant_type"), "refresh_token") == 0)
	{
		if (g_strcmp0(g_hash_table_lookup(form, "refresh_token"), "oidc_refresh_TOKEN") != 0)
		{
			th_respond(msg, 400, "{\"error\":\"invalid_grant\"}");
			return;
		}
		th_respond(msg, 200, "{\"access_token\":\"oidc_access_TOKEN2\",\"token_type\":\"Bearer\","
		                     "\"refresh_token\":\"oidc_refresh_TOKEN2\",\"expires_in\":300}");
		return;
	}
	if (form == NULL || g_strcmp0(g_hash_table_lookup(form, "code"), "the-code") != 0)
	{
		th_respond(msg, 400, "{\"error\":\"invalid_grant\"}");
		return;
	}
	th_respond(msg, 200, "{\"access_token\":\"oidc_access_TOKEN\",\"token_type\":\"Bearer\","
	                     "\"refresh_token\":\"oidc_refresh_TOKEN\",\"expires_in\":300}");
}

/* The servers of this program that are stopped. */
static guint th_servers_gone = 0;

/* An account can have a request under way when its test ends (its keys, the
 * key backup), and on a slow computer the request comes after the server is
 * gone: lattice warns, rightly, but in the middle of the next test, which
 * would end for it.  A server that runs refuses no connection, so such a
 * warning can only be about one that was stopped. */
static gboolean
th_warning_is_fatal(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)user_data;
	return th_servers_gone == 0 || (level & G_LOG_LEVEL_WARNING) == 0 || message == NULL ||
	       strstr(message, "Request to the homeserver failed: ") == NULL ||
	       (strstr(message, "Could not connect to 127.0.0.1") == NULL &&
	        strstr(message, "Connection reset by peer") == NULL);
}

static GLogFunc th_previous_log = NULL;

/* GLib's own handler writes "Bail out!" for a warning, before it asks
 * whether that one is fatal. */
static void
th_log(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	if (th_warning_is_fatal(domain, level, message, NULL))
		th_previous_log(domain, level, message, user_data);
	else
		g_test_message("after its server was gone: %s", message);
}

/*
 * th_server_new:
 *
 * The mock with every route an account uses.  @oidc publishes OAuth 2.0
 * metadata (registration, token, whoami) besides password and SSO login.
 */
G_GNUC_UNUSED static ThServer *
th_server_new(
	gboolean oidc
){
	ThServer *th;
	GLogFunc previous;
	const gchar *base;

	/* GLib forgets both before each test */
	g_test_log_set_fatal_handler(th_warning_is_fatal, NULL);
	previous = g_log_set_default_handler(th_log, NULL);
	if (previous != th_log)
		th_previous_log = previous;
	th = g_new0(ThServer, 1);
	th->mock = mock_homeserver_new();
	th->sync = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, th_sync_queue_free);
	th->delayed = g_ptr_array_new_with_free_func(g_free);
	th->oidc = oidc;
	base = mock_homeserver_get_url(th->mock);

	mock_homeserver_add_handler(th->mock, "GET", "/_matrix/client/versions", th_versions_handler, th);
	mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v3/login", 200,
	                             "{\"flows\":[{\"type\":\"m.login.password\"},{\"type\":\"m.login.sso\"},"
	                             "{\"type\":\"m.login.token\"}]}", NULL, NULL);
	mock_homeserver_add_handler(th->mock, "POST", "/_matrix/client/v3/login", th_login_handler, th);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/logout", 200, "{}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/user/*", 200, "{\"filter_id\":\"f1\"}",
	                             NULL, NULL);
	mock_homeserver_add_handler(th->mock, "PUT", "/_matrix/client/v3/user/*", th_user_put_handler, th);
	mock_homeserver_add_response(th->mock, "DELETE", "/_matrix/client/v3/user/*", 200, "{}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v3/profile/*", 200,
	                             "{\"displayname\":\"Alice Liddell\"}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "PUT", "/_matrix/client/v3/profile/*", 200, "{}", NULL, NULL);
	mock_homeserver_add_handler(th->mock, "GET", TH_SYNC_PATH, th_sync_handler, th);
	mock_homeserver_add_handler(th->mock, "PUT", "/_matrix/client/v3/rooms/*", th_rooms_put_handler, th);
	mock_homeserver_add_handler(th->mock, "GET", "/_matrix/client/unstable/org.matrix.msc4140/delayed_events",
	                            th_delayed_handler, th);
	mock_homeserver_add_handler(th->mock, "POST", "/_matrix/client/unstable/org.matrix.msc4140/delayed_events/*",
	                            th_delayed_handler, th);
	mock_homeserver_add_handler(th->mock, "POST", "/_matrix/client/v3/rooms/*", th_rooms_post_handler, th);
	mock_homeserver_add_handler(th->mock, "GET", "/_matrix/client/v3/rooms/*", th_rooms_get_handler, th);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/join/*", 200,
	                             "{\"room_id\":\"!joined:mock.test\"}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/createRoom", 200,
	                             "{\"room_id\":\"!created:mock.test\"}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/publicRooms", 200,
	                             "{\"chunk\":[{\"room_id\":\"!pub:mock.test\",\"name\":\"Public\\u0007 Square\","
	                             "\"num_joined_members\":42,\"canonical_alias\":\"#square:mock.test\","
	                             "\"world_readable\":true,\"avatar_url\":\"https://evil.example/x.png\"},"
	                             "{\"room_id\":\"not a room id\"}],\"next_batch\":\"p2\"}", NULL, NULL);
	mock_homeserver_add_handler(th->mock, "GET", "/_matrix/client/v3/account/whoami", th_whoami_handler, th);
	mock_homeserver_add_handler(th->mock, "POST", "/_matrix/media/v3/upload", th_upload_handler, th);
	/* every account starts its crypto machine: a minimal key service */
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/keys/upload", 200,
	                             "{\"one_time_key_counts\":{\"signed_curve25519\":50}}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/keys/query", 200,
	                             "{\"device_keys\":{},\"failures\":{}}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "POST", "/_matrix/client/v3/keys/claim", 200,
	                             "{\"one_time_keys\":{},\"failures\":{}}", NULL, NULL);
	mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v3/room_keys/version", 404,
	                             "{\"errcode\":\"M_NOT_FOUND\",\"error\":\"No backup\"}", NULL, NULL);
	if (oidc)
	{
		g_autofree gchar *metadata = g_strdup_printf(
			"{\"issuer\":\"%s/\",\"authorization_endpoint\":\"%s/authorize\","
			"\"token_endpoint\":\"%s/token\",\"registration_endpoint\":\"%s/register\","
			"\"response_types_supported\":[\"code\"],\"grant_types_supported\":[\"authorization_code\","
			"\"refresh_token\"],\"code_challenge_methods_supported\":[\"S256\"]}",
			base, base, base, base);

		mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v1/auth_metadata", 200, metadata, NULL, NULL);
		mock_homeserver_add_response(th->mock, "POST", "/register", 201, "{\"client_id\":\"lattice-client\"}",
		                             NULL, NULL);
		mock_homeserver_add_handler(th->mock, "POST", "/token", th_oidc_token_handler, th);
	}
	return th;
}

G_GNUC_UNUSED static void
th_server_free(
	ThServer *th
){
	GHashTableIter iter;
	gpointer value;
	gint64 end;
	gint64 quiet;

	g_clear_pointer(&th->daemons, g_ptr_array_unref);
	/* answer held polls so their connections can close */
	g_hash_table_iter_init(&iter, th->sync);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		ThSyncQueue *q = value;

		if (q->pending != NULL)
		{
			g_signal_handlers_disconnect_by_func(q->pending, th_on_pending_finished, q);
			th_respond(q->pending, 200, "{\"next_batch\":\"end\"}");
			soup_server_message_unpause(q->pending);
			g_clear_object(&q->pending);
		}
	}
	th_release_send(th);
	th_release_post(th);
	/* what a client has under way still gets its answer */
	end = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
	quiet = g_get_monotonic_time();
	while (g_get_monotonic_time() - quiet < 50 * 1000 && g_get_monotonic_time() < end)
	{
		if (g_main_context_iteration(NULL, FALSE))
			quiet = g_get_monotonic_time();
		else
			g_usleep(500);
	}
	mock_homeserver_free(th->mock);
	th_servers_gone++;
	g_hash_table_unref(th->sync);
	g_free(th->oidc_device);
	g_free(th->expired_token);
	g_free(th->messages_body);
	g_clear_pointer(&th->history, g_ptr_array_unref);
	g_clear_object(&th->held_messages);
	g_free(th->held_body);
	g_free(th->members_body);
	g_free(th->context_body);
	g_free(th->versions_body);
	g_ptr_array_unref(th->delayed);
	g_clear_pointer(&th->last_upload, g_bytes_unref);
	g_free(th);
}

G_GNUC_UNUSED static const gchar *
th_url(
	ThServer *th
){
	return mock_homeserver_get_url(th->mock);
}

/* A config that lets the account talk plain http to the loopback mock. */
G_GNUC_UNUSED static LatticeConfig *
th_config_new(void)
{
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;

	config = lattice_config_new();
	g_assert_true(lattice_config_set_boolean(config, "matrix.allow_insecure_loopback", TRUE, &error));
	g_assert_no_error(error);
	return config;
}

/* A fresh data directory under XDG_DATA_HOME for one test's manager. */
G_GNUC_UNUSED static gchar *
th_fresh_dir(void)
{
	gchar *dir;

	g_assert_cmpint(g_mkdir_with_parents(g_get_user_data_dir(), 0700), ==, 0);
	dir = g_build_filename(g_get_user_data_dir(), "case-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(dir, 0700));
	return dir;
}

/* @manager becomes a client of the daemon and hears what it has. */
G_GNUC_UNUSED static void
th_attach(
	ThDaemon              *d,
	LatticeAccountManager *manager
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	g_clear_object(&d->client);
	g_clear_weak_pointer(&d->manager);
	g_set_weak_pointer(&d->manager, G_OBJECT(manager));
	d->client = lattice_daemon_client_attach_accounts(manager, "test", LATTICE_DAEMON_CLIENT_WINDOW, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(d->client);
	lattice_account_manager_load_async(manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
}

G_GNUC_UNUSED static void
th_daemon_free(
	gpointer data
){
	ThDaemon *d = data;

	g_clear_weak_pointer(&d->manager);
	lattice_daemon_shutdown(d->daemon);
	g_clear_object(&d->client);
	g_clear_object(&d->daemon);
	g_clear_object(&d->app);
	g_free(d);
}

/*
 * th_use_daemon:
 *
 * With LATTICE_TEST_DAEMON (`make test-through-daemon`) @manager's
 * accounts are a daemon's, in this process, and @manager is its client;
 * without, nothing.  Call it before the first sign-in or load.  A second
 * manager of the same store is another client of the same daemon.
 */
G_GNUC_UNUSED static void
th_use_daemon(
	ThServer              *th,
	LatticeAccountManager *manager
){
	g_autoptr(GError) error = NULL;
	GObject *secrets;
	ThDaemon *d;
	guint i;

	if (g_getenv("LATTICE_TEST_DAEMON") == NULL)
		return;
	if (th->daemons == NULL)
		th->daemons = g_ptr_array_new_with_free_func(th_daemon_free);
	for (i = 0; i < th->daemons->len; i++)
	{
		d = th->daemons->pdata[i];
		if (d->manager == manager && d->client != NULL)
			return;
		if (g_strcmp0(lattice_account_manager_get_data_dir(manager),
		              lattice_account_manager_get_data_dir(lattice_app_get_accounts(d->app))) == 0)
		{
			th_attach(d, manager);
			return;
		}
	}
	d = g_new0(ThDaemon, 1);
	d->app = lattice_app_new(lattice_account_manager_get_config(manager));
	lattice_account_manager_set_data_dir(lattice_app_get_accounts(d->app), lattice_account_manager_get_data_dir(manager));
	secrets = lattice_account_manager_get_secret_store(manager);
	if (secrets != NULL)
		g_assert_true(lattice_account_manager_set_secret_store(lattice_app_get_accounts(d->app), secrets, &error));
	else
		lattice_account_manager_use_memory_secrets(lattice_app_get_accounts(d->app));
	g_assert_no_error(error);
	d->daemon = lattice_daemon_new(d->app);
	g_ptr_array_add(th->daemons, d);
	g_assert_true(lattice_daemon_start(d->daemon, &error));
	g_assert_no_error(error);
	th_attach(d, manager);
}

/* The daemons' clients whose lattice is gone hang up, as a program that
 * quits does; the daemons stay.  Without a daemon this does nothing. */
G_GNUC_UNUSED static void
th_leave_daemon(
	ThServer *th
){
	guint i;

	for (i = 0; th->daemons != NULL && i < th->daemons->len; i++)
	{
		ThDaemon *d = th->daemons->pdata[i];

		if (d->manager == NULL)
			g_clear_object(&d->client);
	}
}

/* Signs @user in with a password and waits for the first sync. */
G_GNUC_UNUSED static LatticeAccount *
th_login(
	ThServer              *th,
	LatticeAccountManager *manager,
	const gchar           *user,
	const gchar           *password,
	const gchar           *token
){
	LatticeAccount *account;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	th_use_daemon(th, manager);

	account = lattice_account_manager_new_account(manager, th_url(th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(account, user, password, NULL, mock_store_result, &result);
	mock_await(&result);
	lattice_account_login_finish(account, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	TH_WAIT_UNTIL(th_sync_idle(th, token));
	return account;
}

/*
 * The most th_collect_files() reads in all.  A test's private XDG
 * directories hold a few kilobytes; anything near this means the test is
 * running against a real home directory (run directly instead of through
 * `make tests`), where reading "every file" once meant a user's whole
 * ~/.local/share and drove the machine into the OOM killer.
 */
#define TH_COLLECT_MAX_BYTES (64 * 1024 * 1024)

/*
 * th_collect_files:
 *
 * Every regular file under @dir, concatenated into @out (to search for
 * leaked secrets).  Only inside the test's own HOME (the private one
 * `make tests` gives each binary): a directory outside it fails the
 * test, as does more than TH_COLLECT_MAX_BYTES.  Symbolic links are not
 * followed.
 */
G_GNUC_UNUSED static void
th_collect_files(
	const gchar *dir,
	GString     *out
){
	g_autoptr(GDir) handle = NULL;
	g_autofree gchar *home_parent = NULL;
	g_autofree gchar *tmp_parent = NULL;
	const gchar *name;

	/*
	 * Never walk a real home: `make tests` gives each binary a fresh
	 * sandbox with HOME=$sandbox/home and TMPDIR=$sandbox/tmp, so the two
	 * share a parent; a real session's HOME and TMPDIR do not.
	 */
	home_parent = g_path_get_dirname(g_get_home_dir());
	tmp_parent = g_path_get_dirname(g_get_tmp_dir());
	if (g_strcmp0(home_parent, tmp_parent) != 0 || !g_str_has_prefix(dir, g_get_home_dir()))
		g_error("th_collect_files: %s is not in a `make tests` sandbox; run the suite with `make tests`", dir);
	handle = g_dir_open(dir, 0, NULL);
	if (handle == NULL)
		return;
	while ((name = g_dir_read_name(handle)) != NULL)
	{
		g_autofree gchar *path = g_build_filename(dir, name, NULL);

		if (g_file_test(path, G_FILE_TEST_IS_SYMLINK))
			continue;
		if (g_file_test(path, G_FILE_TEST_IS_DIR))
			th_collect_files(path, out);
		else if (g_file_test(path, G_FILE_TEST_IS_REGULAR))
		{
			g_autofree gchar *contents = NULL;
			gsize len;

			if (g_file_get_contents(path, &contents, &len, NULL))
			{
				if (out->len + len > TH_COLLECT_MAX_BYTES)
					g_error("th_collect_files: more than %d bytes under the test's XDG directories; "
					        "is this a real home? run the suite with `make tests`", TH_COLLECT_MAX_BYTES);
				g_string_append_len(out, contents, (gssize)len);
			}
		}
	}
}

/* The last request to a path starting with @prefix, or NULL. */
G_GNUC_UNUSED static const MockRequest *
th_last_prefix(
	ThServer    *th,
	const gchar *method,
	const gchar *prefix
){
	guint i;

	for (i = th->mock->requests->len; i > 0; i--)
	{
		const MockRequest *request = g_ptr_array_index(th->mock->requests, i - 1);

		if ((method == NULL || g_strcmp0(request->method, method) == 0) && g_str_has_prefix(request->path, prefix))
			return request;
	}
	return NULL;
}

/* How many requests went to paths starting with @prefix. */
G_GNUC_UNUSED static guint
th_count_prefix(
	ThServer    *th,
	const gchar *method,
	const gchar *prefix
){
	guint i;
	guint n;

	n = 0;
	for (i = 0; i < th->mock->requests->len; i++)
	{
		const MockRequest *request = g_ptr_array_index(th->mock->requests, i);

		if ((method == NULL || g_strcmp0(request->method, method) == 0) && g_str_has_prefix(request->path, prefix))
			n++;
	}
	return n;
}

#endif /* LATTICE_TEST_HOMESERVER_H */
