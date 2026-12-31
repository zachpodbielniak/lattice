/* lattice-mock-hs.c - a scripted homeserver on 127.0.0.1 for `make gui-smoke`
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not a test suite (no tests/test-*.c name): a helper binary.  It serves
 * lattice-test-e2ee.h's in-process homeserver (users alice / "correct
 * horse" and bob / "battery staple", rooms with a little history) on a
 * random loopback port, prints "url <base url>" on stdout and serves
 * until SIGINT or SIGTERM.  tools/lattice-gui-smoke.sh points a headless
 * lattice at it.  Nothing leaves 127.0.0.1.
 *
 * Usage: lattice-mock-hs [--long N | --spaces N | --emoji]
 *
 * --long N adds "Old friends", a chat of N messages spread over the past
 * months (one every three hours), of which the first sync brings only the
 * newest MOCK_LONG_SYNC: what searching back is tried on.  The word
 * "dentist" is in one recent message, in the one worth finding six weeks
 * back, and in the second; every 150th message is encrypted with a key
 * nobody has.
 *
 * --spaces N adds N spaces, "Space 0" and on.  Alice may change all but
 * "Space 1".
 *
 * --emoji gives Alice custom emoji of her own and "Design review" some, two
 * of them the same as hers.
 *
 * A room put into a space or taken out, a room's published addresses and
 * its emoji come back with the next sync, as from a real server; it keeps the local
 * addresses and what its public directory lists.
 *
 * SIGUSR1 makes bob say "Knock N" in the lobby: what comes in while lattice
 * is not on the screen is tried on it.
 *
 * Profiles can be changed (a name, a picture), and every picture asked for
 * is a line "download <media id>" on stdout: the smoke test counts them.
 */

#include "lattice-test-e2ee.h"

#include <glib-unix.h>
#include <stdio.h>

/* Messages seeded before the lobby's newest, and the sync batch size:
 * a limited first sync shows MOCK_SYNC_LIMIT events, the rest comes
 * from /messages when the frontend asks for older history. */
#define MOCK_HISTORY    (40)
#define MOCK_SYNC_LIMIT (5)

/* --long: the sync batch, how far apart its messages are, which one (from
 * the newest) is the one to find, and the most it makes. */
#define MOCK_LONG_SYNC    (30)
#define MOCK_LONG_STEP_MS (G_GINT64_CONSTANT(3) * 3600 * 1000)
#define MOCK_LONG_FIND    (340)
#define MOCK_LONG_MAX     (200000)

#define MOCK_SPACES_MAX (100)
#define MOCK_ROOMS_PATH "/_matrix/client/v3/rooms/"
#define MOCK_CHILD_PATH "/state/m.space.child/"
#define MOCK_ALIAS_PATH "/state/m.room.canonical_alias/"
#define MOCK_EMOTES_PATH "/state/im.ponies.room_emotes/"
#define MOCK_DIRECTORY_PATH "/_matrix/client/v3/directory/"

static gboolean
on_signal(
	gpointer user_data
){
	g_main_loop_quit(user_data);
	return G_SOURCE_REMOVE;
}

/* A state or message event appended to @room_id's timeline, sent at @ts. */
static void
add_event_at(
	E2Server    *server,
	const gchar *room_id,
	const gchar *type,
	const gchar *state_key,
	const gchar *sender,
	const gchar *content_json,
	gint64       ts
){
	JsonObject *room;
	JsonObject *event;
	g_autofree gchar *id = NULL;

	room = json_object_get_object_member(server->rooms, room_id);
	event = json_object_new();
	id = g_strdup_printf("$seed%u", ++server->next_event);
	json_object_set_string_member(event, "type", type);
	if (state_key != NULL)
		json_object_set_string_member(event, "state_key", state_key);
	json_object_set_string_member(event, "event_id", id);
	json_object_set_string_member(event, "sender", sender);
	json_object_set_int_member(event, "origin_server_ts", ts);
	json_object_set_object_member(event, "content", e2_parse(content_json));
	json_array_add_object_element(e2_array(room, "events"), event);
}

/* add_event_at(), a minute ago. */
static void
add_event(
	E2Server    *server,
	const gchar *room_id,
	const gchar *type,
	const gchar *state_key,
	const gchar *sender,
	const gchar *content_json
){
	add_event_at(server, room_id, type, state_key, sender, content_json, g_get_real_time() / 1000 - 60000);
}

/* --long: a chat with months of history (see the top of this file). */
static void
add_long_room(
	E2Server *server,
	guint     n
){
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	static const gchar *const talk[] = {
		"Morning! Did you sleep at all?", "The train is late again", "Soup is on, come over whenever",
		"I left your umbrella in the hall", "Are we still on for Thursday?", "That film was longer than I remembered",
		"Found the receipt, it was in the blue folder", "The cat has opinions about the new chair",
		"Can you send me the recipe later?", "Back home now", "Rain until Friday, they say",
		"Happy to drive if you bring snacks", "The bakery on the corner has closed",
	};
	gint64 now = g_get_real_time() / 1000 - 5 * 60 * 1000;
	JsonArray *events;
	guint i;

	e2_create_room(server, "!friends:mock.test", both);
	/* created when its history says, not at the start of the epoch */
	events = e2_array(e2_child(server->rooms, "!friends:mock.test"), "events");
	for (i = 0; i < json_array_get_length(events); i++)
		json_object_set_int_member(json_array_get_object_element(events, i), "origin_server_ts",
		                           now - (gint64)n * MOCK_LONG_STEP_MS);
	add_event_at(server, "!friends:mock.test", "m.room.member", TH_BOB, TH_BOB,
	             "{\"membership\":\"join\",\"displayname\":\"Bob Moreno\"}", now - (gint64)n * MOCK_LONG_STEP_MS);
	add_event_at(server, "!friends:mock.test", "m.room.name", "", TH_BOB, "{\"name\":\"Old friends\"}",
	             now - (gint64)n * MOCK_LONG_STEP_MS);
	for (i = 0; i < n; i++)
	{
		guint left = n - 1 - i;   /* messages after this one */
		const gchar *sender = i % 3 == 0 ? TH_ALICE : TH_BOB;
		gint64 ts = now - (gint64)left * MOCK_LONG_STEP_MS;
		const gchar *body = talk[(i * 7 + i / 13) % G_N_ELEMENTS(talk)];
		g_autofree gchar *content = NULL;

		if (left == MOCK_LONG_FIND)
			body = "My dentist is Dr. Okafor on Maple Street, ask for a morning slot";
		else if (left == 12)
			body = "Long day, the dentist ran an hour late";
		else if (i == 1)
			body = "Never going back to that dentist";
		if (i % 150 == 149)
		{
			add_event_at(server, "!friends:mock.test", "m.room.encrypted", NULL, sender,
			             "{\"algorithm\":\"m.megolm.v1.aes-sha2\",\"ciphertext\":\"AwgAEnACgAkLmt6qF84IK\","
			             "\"session_id\":\"gone\",\"device_id\":\"OLD\",\"sender_key\":\"k\"}", ts);
			continue;
		}
		content = g_strdup_printf("{\"msgtype\":\"m.text\",\"body\":\"%s\"}", body);
		add_event_at(server, "!friends:mock.test", "m.room.message", NULL, sender, content, ts);
	}
	server->timeline_limit = MOCK_LONG_SYNC;
}

/* The small picture two emoji are, under two addresses, and another. */
static void
on_emoji_picture(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	(void)mock;
	(void)user_data;
	th_respond(msg, 200, g_str_has_suffix(request->path, "_other") ? "another picture" : "one picture");
}

/* --emoji: ":party:" is one file, ":ship_it:" the same bytes twice, ":wave:"
 * two pictures, and ":cat:" and ":dog:" are Alice's alone. */
static void
add_emoji(
	E2Server *server
){
	json_object_set_object_member(e2_child(server->account_data, TH_ALICE), "im.ponies.user_emotes", e2_parse(
		"{\"pack\":{\"display_name\":\"Mine\",\"usage\":[\"emoticon\"]},\"images\":{"
		"\"party\":{\"url\":\"mxc://mock.test/emoji_party\"},\"ship_it\":{\"url\":\"mxc://mock.test/emoji_ship\"},"
		"\"wave\":{\"url\":\"mxc://mock.test/emoji_wave\"},\"cat\":{\"url\":\"mxc://mock.test/emoji_cat\"},"
		"\"dog\":{\"url\":\"mxc://mock.test/emoji_dog\"}}}"));
	add_event(server, "!design:mock.test", "im.ponies.room_emotes", "", TH_ALICE,
	          "{\"pack\":{\"display_name\":\"Room emoji\",\"usage\":[\"emoticon\"]},\"images\":{"
	          "\"party\":{\"url\":\"mxc://mock.test/emoji_party\"},\"ship_it\":{\"url\":\"mxc://mock.test/emoji_ship2\"},"
	          "\"wave\":{\"url\":\"mxc://mock.test/emoji_wave_other\"}}}");
	mock_homeserver_add_handler(server->th->mock, "GET", "/_matrix/client/v1/media/download/mock.test/emoji_*",
	                            on_emoji_picture, NULL);
}

/* The profile of @user: "Alice Liddell" and "Bob Moreno", no pictures. */
static JsonObject *
profile_of(
	JsonObject  *profiles,
	const gchar *user
){
	if (!json_object_has_member(profiles, user))
	{
		JsonObject *profile = json_object_new();

		json_object_set_string_member(profile, "displayname",
		                              g_str_equal(user, TH_BOB) ? "Bob Moreno" : "Alice Liddell");
		json_object_set_object_member(profiles, user, profile);
	}
	return json_object_get_object_member(profiles, user);
}

/* GET, PUT and DELETE /profile/{user}[/{field}] */
static void
on_profile(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	g_auto(GStrv) parts = g_strsplit(request->path + strlen("/_matrix/client/v3/profile/"), "/", 2);
	g_autofree gchar *user = g_uri_unescape_string(parts[0] != NULL ? parts[0] : "", NULL);
	JsonObject *profile = profile_of(user_data, user != NULL ? user : "");
	const gchar *field = parts[0] != NULL ? parts[1] : NULL;
	g_autofree gchar *reply = NULL;

	(void)mock;
	if (g_str_equal(request->method, "GET"))
	{
		reply = e2_text(profile);
		th_respond(msg, 200, reply);
		return;
	}
	if (field != NULL)
	{
		g_autoptr(JsonObject) body = e2_parse(request->body);
		const gchar *value = body != NULL ? json_object_get_string_member_with_default(body, field, "") : "";

		/* an empty value is none */
		if (*value != '\0')
			json_object_set_string_member(profile, field, value);
		else if (json_object_has_member(profile, field))
			json_object_remove_member(profile, field);
	}
	th_respond(msg, 200, "{}");
}

/* How long a picture takes: longer than the client needs to ask twice, so
 * that asking again for one on its way is seen in the count. */
#define MOCK_PICTURE_MS (200)

static gboolean
send_picture(
	gpointer user_data
){
	soup_server_message_unpause(user_data);
	return G_SOURCE_REMOVE;
}

/* A picture, whole also as a thumbnail, after a moment; said on stdout. */
static void
on_media(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	const gchar *slash = strrchr(request->path, '/');

	printf("download %s\n", slash != NULL ? slash + 1 : "");
	fflush(stdout);
	h_download(mock, msg, request, user_data);
	/* only this answer waits, not the server */
	soup_server_message_pause(msg);
	g_timeout_add_full(G_PRIORITY_DEFAULT, MOCK_PICTURE_MS, send_picture, g_object_ref(msg), g_object_unref);
}

/* A change of a space's rooms, a room's addresses or its emoji, kept and
 * synced. */
static void
on_rooms_put(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	E2Server *server = user_data;
	const gchar *type = "m.space.child";
	const gchar *part = MOCK_CHILD_PATH;
	const gchar *at = strstr(request->path, part);
	g_autofree gchar *room = NULL;

	if (at == NULL)
	{
		type = "m.room.canonical_alias";
		part = MOCK_ALIAS_PATH;
		at = strstr(request->path, part);
	}
	if (at == NULL)
	{
		type = "im.ponies.room_emotes";
		part = MOCK_EMOTES_PATH;
		at = strstr(request->path, part);
	}
	if (at == NULL)
	{
		h_rooms_put(mock, msg, request, server);
		return;
	}
	room = g_strndup(request->path + strlen(MOCK_ROOMS_PATH), (gsize)(at - request->path) - strlen(MOCK_ROOMS_PATH));
	th_rooms_put_handler(mock, msg, request, server->th);
	add_event(server, room, type, at + strlen(part), TH_ALICE, request->body);
	e2_kick(server);
}

/* Local addresses ("alias" -> room id) and the listed rooms ("room id"). */
static GHashTable *aliases;

static void
on_directory(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	const gchar *what = request->path + strlen(MOCK_DIRECTORY_PATH);

	(void)mock;
	(void)user_data;
	if (g_str_has_prefix(what, "list/room/"))
	{
		what += strlen("list/room/");
		if (g_strcmp0(request->method, "GET") == 0)
			th_respond(msg, 200, g_hash_table_contains(aliases, what) ? "{\"visibility\":\"public\"}"
			                                                         : "{\"visibility\":\"private\"}");
		else
		{
			if (strstr(request->body, "public") != NULL)
				g_hash_table_replace(aliases, g_strdup(what), g_strdup(""));
			else
				g_hash_table_remove(aliases, what);
			th_respond(msg, 200, "{}");
		}
		return;
	}
	what += strlen("room/");
	if (g_strcmp0(request->method, "DELETE") == 0)
		g_hash_table_remove(aliases, what);
	else
	{
		g_autoptr(JsonObject) body = e2_parse(request->body);

		g_hash_table_replace(aliases, g_strdup(what), g_strdup(json_object_get_string_member(body, "room_id")));
	}
	th_respond(msg, 200, "{}");
}

static void
on_rooms_get(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	g_autoptr(GString) list = NULL;
	g_autofree gchar *room = NULL;
	GHashTableIter iter;
	gpointer alias;
	gpointer id;

	if (!g_str_has_suffix(request->path, "/aliases"))
	{
		h_rooms_get(mock, msg, request, user_data);
		return;
	}
	room = g_strndup(request->path + strlen(MOCK_ROOMS_PATH),
	                 strlen(request->path) - strlen(MOCK_ROOMS_PATH) - strlen("/aliases"));
	list = g_string_new("{\"aliases\":[");
	g_hash_table_iter_init(&iter, aliases);
	while (g_hash_table_iter_next(&iter, &alias, &id))
		if (g_strcmp0(id, room) == 0)
			g_string_append_printf(list, "%s\"%s\"", list->str[list->len - 1] == '[' ? "" : ",", (const gchar *)alias);
	g_string_append(list, "]}");
	th_respond(msg, 200, list->str);
}

static void
add_spaces(
	E2Server *server,
	guint     n
){
	static const gchar *const alice[] = { TH_ALICE, NULL };
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autofree gchar *id = g_strdup_printf("!space%u:mock.test", i);
		g_autofree gchar *name = g_strdup_printf("{\"name\":\"Space %u\"}", i);
		JsonArray *events;

		e2_create_room(server, id, alice);
		events = e2_array(e2_child(server->rooms, id), "events");
		json_object_set_string_member(e2_child(json_array_get_object_element(events, 0), "content"), "type", "m.space");
		if (i == 1)
			add_event(server, id, "m.room.power_levels", "", TH_ALICE,
			          "{\"users\":{\"" TH_ALICE "\":0},\"state_default\":50}");
		add_event(server, id, "m.room.name", "", TH_ALICE, name);
	}
}

/* SIGUSR1: a new message */
static gboolean
on_knock(
	gpointer user_data
){
	static guint n = 0;
	g_autofree gchar *content = g_strdup_printf("{\"msgtype\":\"m.text\",\"body\":\"Knock %u\"}", ++n);

	add_event(user_data, "!lobby:mock.test", "m.room.message", NULL, TH_BOB, content);
	return G_SOURCE_CONTINUE;
}

int
main(
	int    argc,
	char **argv
){
	E2Server *server;
	g_autoptr(JsonObject) profiles = json_object_new();
	g_autoptr(GMainLoop) loop = NULL;
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	guint64 n_long = 0;
	guint64 n_spaces = 0;
	guint i;

	if (argc != 1 &&
	    !(argc == 2 && g_strcmp0(argv[1], "--emoji") == 0) &&
	    !(argc == 3 && g_strcmp0(argv[1], "--long") == 0 &&
	      g_ascii_string_to_unsigned(argv[2], 10, 1, MOCK_LONG_MAX, &n_long, NULL)) &&
	    !(argc == 3 && g_strcmp0(argv[1], "--spaces") == 0 &&
	      g_ascii_string_to_unsigned(argv[2], 10, 1, MOCK_SPACES_MAX, &n_spaces, NULL)))
	{
		fprintf(stderr, "usage: lattice-mock-hs [--long N | --spaces N | --emoji]\n");
		return 2;
	}
	server = e2_server_new();
	mock_homeserver_add_handler(server->th->mock, "GET", "/_matrix/client/v3/profile/*", on_profile, profiles);
	mock_homeserver_add_handler(server->th->mock, "PUT", "/_matrix/client/v3/profile/*", on_profile, profiles);
	mock_homeserver_add_handler(server->th->mock, "DELETE", "/_matrix/client/v3/profile/*", on_profile, profiles);
	mock_homeserver_add_handler(server->th->mock, "GET", "/_matrix/client/v1/media/download/*", on_media, server);
	mock_homeserver_add_handler(server->th->mock, "GET", "/_matrix/client/v1/media/thumbnail/*", on_media, server);
	aliases = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	mock_homeserver_add_handler(server->th->mock, "PUT", MOCK_ROOMS_PATH "*", on_rooms_put, server);
	mock_homeserver_add_handler(server->th->mock, "GET", MOCK_ROOMS_PATH "*", on_rooms_get, server);
	mock_homeserver_add_handler(server->th->mock, "GET", MOCK_DIRECTORY_PATH "*", on_directory, server);
	mock_homeserver_add_handler(server->th->mock, "PUT", MOCK_DIRECTORY_PATH "*", on_directory, server);
	mock_homeserver_add_handler(server->th->mock, "DELETE", MOCK_DIRECTORY_PATH "*", on_directory, server);
	e2_create_room(server, "!lobby:mock.test", both);
	add_event(server, "!lobby:mock.test", "m.room.name", "", TH_BOB, "{\"name\":\"Smoke test lobby\"}");
	add_event(server, "!lobby:mock.test", "m.room.topic", "", TH_BOB,
	          "{\"topic\":\"A scripted room on a mock homeserver\"}");
	add_event(server, "!lobby:mock.test", "m.room.message", NULL, TH_BOB,
	          "{\"msgtype\":\"m.text\",\"body\":\"Welcome! This room lives on 127.0.0.1.\"}");
	/* the first sync is limited, as after a night offline: the rest is history */
	server->timeline_limit = MOCK_SYNC_LIMIT;
	e2_create_room(server, "!design:mock.test", both);
	add_event(server, "!design:mock.test", "m.room.name", "", TH_ALICE, "{\"name\":\"Design review\"}");
	add_event(server, "!design:mock.test", "m.room.power_levels", "", TH_ALICE,
	          "{\"users\":{\"" TH_ALICE "\":100},\"state_default\":50}");
	/* the room the frontend opens first: history older than the first
	 * sync's batch, which only /messages has */
	for (i = 1; i <= MOCK_HISTORY; i++)
	{
		g_autofree gchar *content = g_strdup_printf("{\"msgtype\":\"m.text\",\"body\":\"Earlier message %u\"}", i);

		add_event(server, "!design:mock.test", "m.room.message", NULL, TH_BOB, content);
	}
	if (argc == 2)
		add_emoji(server);
	if (n_long > 0)
		add_long_room(server, (guint)n_long);
	if (n_spaces > 0)
		add_spaces(server, (guint)n_spaces);
	printf("url %s\n", th_url(server->th));
	fflush(stdout);

	loop = g_main_loop_new(NULL, FALSE);
	g_unix_signal_add(SIGINT, on_signal, loop);
	g_unix_signal_add(SIGTERM, on_signal, loop);
	g_unix_signal_add(SIGUSR1, on_knock, server);
	g_main_loop_run(loop);
	e2_server_free(server);
	g_hash_table_unref(aliases);
	return 0;
}
