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
 * Usage: lattice-mock-hs
 */

#include "lattice-test-e2ee.h"

#include <glib-unix.h>
#include <stdio.h>

/* Messages seeded before the lobby's newest, and the sync batch size:
 * a limited first sync shows MOCK_SYNC_LIMIT events, the rest comes
 * from /messages when the frontend asks for older history. */
#define MOCK_HISTORY    (40)
#define MOCK_SYNC_LIMIT (5)

static gboolean
on_signal(
	gpointer user_data
){
	g_main_loop_quit(user_data);
	return G_SOURCE_REMOVE;
}

/* A state or message event appended to @room_id's timeline. */
static void
add_event(
	E2Server    *server,
	const gchar *room_id,
	const gchar *type,
	const gchar *state_key,
	const gchar *sender,
	const gchar *content_json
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
	json_object_set_int_member(event, "origin_server_ts", g_get_real_time() / 1000 - 60000);
	json_object_set_object_member(event, "content", e2_parse(content_json));
	json_array_add_object_element(e2_array(room, "events"), event);
}

int
main(
	int    argc,
	char **argv
){
	E2Server *server;
	g_autoptr(GMainLoop) loop = NULL;
	static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };
	guint i;

	server = e2_server_new();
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
	/* the room the frontend opens first: history older than the first
	 * sync's batch, which only /messages has */
	for (i = 1; i <= MOCK_HISTORY; i++)
	{
		g_autofree gchar *content = g_strdup_printf("{\"msgtype\":\"m.text\",\"body\":\"Earlier message %u\"}", i);

		add_event(server, "!design:mock.test", "m.room.message", NULL, TH_BOB, content);
	}
	printf("url %s\n", th_url(server->th));
	fflush(stdout);

	loop = g_main_loop_new(NULL, FALSE);
	g_unix_signal_add(SIGINT, on_signal, loop);
	g_unix_signal_add(SIGTERM, on_signal, loop);
	g_main_loop_run(loop);
	e2_server_free(server);
	return 0;
}
