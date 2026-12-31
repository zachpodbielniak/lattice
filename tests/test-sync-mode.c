/* test-sync-mode.c - matrix.sync_mode: auto, sliding sync and /sync v2
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An account signs in to the in-process mock homeserver
 * (lattice-test-homeserver.h) with each value of matrix.sync_mode.  The
 * mock answers /versions with or without the simplified sliding sync
 * feature (org.matrix.simplified_msc3575) and serves both sync APIs: /sync
 * v2 from the scripted queue, simplified sliding sync (MSC4186) from a
 * handler here that returns one batch with a room and then holds its long
 * poll.  The tests check which API the account uses
 * (LatticeAccount:sync-api), that only that API is requested, and that a
 * room delivered by sliding sync reaches the room list.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define SLIDING_PATH  "/_matrix/client/unstable/org.matrix.simplified_msc3575/sync"
#define SLIDING_ROOM  "!sliding:mock.test"
#define VERSIONS_PLAIN "{\"versions\":[\"v1.11\",\"v1.12\"]}"
#define VERSIONS_SLIDING \
	"{\"versions\":[\"v1.11\",\"v1.12\"],\"unstable_features\":{\"org.matrix.simplified_msc3575\":true}}"

/* The first sliding sync answer: one joined room with a name and a message. */
#define SLIDING_BODY \
	"{\"pos\":\"p1\",\"lists\":{\"all\":{\"count\":1,\"ops\":[{\"op\":\"SYNC\",\"range\":[0,0]," \
	"\"room_ids\":[\"" SLIDING_ROOM "\"]}]}},\"rooms\":{\"" SLIDING_ROOM "\":{" \
	"\"required_state\":[{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\"," \
	"\"event_id\":\"$create\",\"origin_server_ts\":1700000000000,\"content\":{\"room_version\":\"11\"}}," \
	"{\"type\":\"m.room.name\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$name\"," \
	"\"origin_server_ts\":1700000000001,\"content\":{\"name\":\"Sliding Lounge\"}}," \
	"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\"," \
	"\"event_id\":\"$me\",\"origin_server_ts\":1700000000002,\"content\":{\"membership\":\"join\"}}]," \
	"\"timeline\":[{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$hello\"," \
	"\"origin_server_ts\":1700000000100,\"content\":{\"msgtype\":\"m.text\",\"body\":\"over sliding sync\"}}]," \
	"\"joined_count\":2,\"invited_count\":0,\"notification_count\":1,\"highlight_count\":0}}}"

/* The poll's answer: a direct chat with Bob (m.direct by the account
 * data extension; Bob's membership in its state), presence never sent. */
#define DM_ROOM "!dm:mock.test"
#define SLIDING_DM_BODY \
	"{\"pos\":\"p1\",\"lists\":{\"all\":{\"count\":1,\"ops\":[{\"op\":\"SYNC\",\"range\":[0,0]," \
	"\"room_ids\":[\"" DM_ROOM "\"]}]}},\"rooms\":{\"" DM_ROOM "\":{" \
	"\"required_state\":[{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"" TH_ALICE "\"," \
	"\"event_id\":\"$dcreate\",\"origin_server_ts\":1700000000000,\"content\":{\"room_version\":\"11\"}}," \
	"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\"," \
	"\"event_id\":\"$dme\",\"origin_server_ts\":1700000000002,\"content\":{\"membership\":\"join\"}}," \
	"{\"type\":\"m.room.member\",\"state_key\":\"" TH_BOB "\",\"sender\":\"" TH_BOB "\"," \
	"\"event_id\":\"$dbob\",\"origin_server_ts\":1700000000003,\"content\":{\"membership\":\"join\"," \
	"\"displayname\":\"Bob\"}}],\"timeline\":[],\"joined_count\":2,\"invited_count\":0}}," \
	"\"extensions\":{\"account_data\":{\"global\":[{\"type\":\"m.direct\",\"content\":{\"" TH_BOB "\":" \
	"[\"" DM_ROOM "\"]}}]}}}"

/* ── a simplified sliding sync endpoint ──────────────────────────────── */

typedef struct
{
	guint              requests;
	SoupServerMessage *pending;  /* a held long poll */
	const gchar       *first;    /* the first answer (NULL: SLIDING_BODY) */
} SlidingServer;

static void
on_pending_finished(
	SoupServerMessage *msg,
	gpointer           user_data
){
	SlidingServer *ss;

	ss = user_data;
	if (ss->pending == msg)
		g_clear_object(&ss->pending);
}

/* The first request gets SLIDING_BODY, every later one is held. */
static void
sliding_handler(
	MockHomeserver    *mock,
	SoupServerMessage *msg,
	const MockRequest *request,
	gpointer           user_data
){
	SlidingServer *ss;

	(void)mock;
	ss = user_data;
	if (th_token_of(request) == NULL)
	{
		th_respond(msg, 401, "{\"errcode\":\"M_MISSING_TOKEN\",\"error\":\"no token\"}");
		return;
	}
	ss->requests++;
	if (ss->requests == 1)
	{
		th_respond(msg, 200, ss->first != NULL ? ss->first : SLIDING_BODY);
		return;
	}
	if (ss->pending != NULL)
	{
		/* only one poll is held; an older one is answered empty */
		g_signal_handlers_disconnect_by_func(ss->pending, on_pending_finished, ss);
		th_respond(ss->pending, 200, "{\"pos\":\"p2\"}");
		soup_server_message_unpause(ss->pending);
		g_clear_object(&ss->pending);
	}
	soup_server_message_pause(msg);
	ss->pending = g_object_ref(msg);
	g_signal_connect(msg, "finished", G_CALLBACK(on_pending_finished), ss);
}

/* ── fixture ─────────────────────────────────────────────────────────── */

typedef struct
{
	ThServer              *th;
	SlidingServer          sliding;
	LatticeConfig         *config;
	LatticeAccountManager *manager;
	LatticeAccount        *account;
	gchar                 *dir;
} Fixture;

/*
 * fixture_init:
 * @mode: matrix.sync_mode
 * @versions: the /versions answer
 *
 * A mock with both sync APIs and a manager whose config pins @mode.
 */
static void
fixture_init(
	Fixture     *f,
	const gchar *mode,
	const gchar *versions
){
	g_autoptr(GError) error = NULL;

	memset(f, 0, sizeof(*f));
	f->th = th_server_new(FALSE);
	f->th->versions_body = g_strdup(versions);
	mock_homeserver_add_handler(f->th->mock, "POST", SLIDING_PATH, sliding_handler, &f->sliding);
	f->config = th_config_new();
	g_assert_true(lattice_config_set_string(f->config, "matrix.sync_mode", mode, &error));
	g_assert_no_error(error);
	f->manager = lattice_account_manager_new(f->config);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(f->manager, f->dir);
	lattice_account_manager_use_memory_secrets(f->manager);
}

/* Signs alice in without waiting for a particular sync API. */
static void
fixture_login(
	Fixture *f
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	f->account = lattice_account_manager_new_account(f->manager, th_url(f->th), &error);
	g_assert_no_error(error);
	g_object_ref(f->account);
	result = NULL;
	lattice_account_login_password_async(f->account, "alice", "correct horse", NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(f->account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
}

static void
fixture_clear(
	Fixture *f
){
	if (f->manager != NULL)
		lattice_account_manager_stop_all(f->manager);
	if (f->sliding.pending != NULL)
	{
		g_signal_handlers_disconnect_by_func(f->sliding.pending, on_pending_finished, &f->sliding);
		th_respond(f->sliding.pending, 200, "{\"pos\":\"end\"}");
		soup_server_message_unpause(f->sliding.pending);
		g_clear_object(&f->sliding.pending);
	}
	g_clear_object(&f->account);
	g_clear_object(&f->manager);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* ── tests ───────────────────────────────────────────────────────────── */

/* matrix.sync_mode: v2 keeps /sync v2 even when the server offers sliding sync. */
static void
test_v2_forced(void)
{
	Fixture f;

	fixture_init(&f, "v2", VERSIONS_SLIDING);
	fixture_login(&f);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	/* the server info has arrived by now (it is asked for at sign-in) */
	TH_WAIT_UNTIL(th_count_prefix(f.th, "GET", "/_matrix/client/versions") >= 1);
	th_spin(100);
	g_assert_cmpstr(lattice_account_get_sync_api(f.account), ==, "v2");
	g_assert_cmpuint(f.sliding.requests, ==, 0);
	fixture_clear(&f);
}

/* matrix.sync_mode: sliding uses sliding sync even when it is not advertised. */
static void
test_sliding_forced(void)
{
	Fixture f;
	LatticeRoomListModel *rooms;
	LatticeRoomListItem *item;

	fixture_init(&f, "sliding", VERSIONS_PLAIN);
	fixture_login(&f);
	g_assert_cmpstr(lattice_account_get_sync_api(f.account), ==, "sliding");
	TH_WAIT_UNTIL(f.sliding.requests >= 2);

	/* the room from the first batch is in the room list, with its preview */
	rooms = lattice_account_get_rooms(f.account);
	TH_WAIT_UNTIL(lattice_room_list_model_lookup(rooms, SLIDING_ROOM) != NULL);
	item = lattice_room_list_model_lookup(rooms, SLIDING_ROOM);
	g_assert_cmpstr(lattice_room_list_item_get_name(item), ==, "Sliding Lounge");
	g_assert_cmpstr(lattice_room_list_item_get_last_message(item), !=, NULL);
	g_assert_nonnull(strstr(lattice_room_list_item_get_last_message(item), "over sliding sync"));

	/* /sync v2 was never asked */
	g_assert_cmpuint(th_count_prefix(f.th, "GET", TH_SYNC_PATH), ==, 0);
	g_assert_cmpint(lattice_account_get_sync_state(f.account), ==, LATTICE_SYNC_STATE_ONLINE);
	fixture_clear(&f);
}

static void
on_sync_api(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	(*(guint *)user_data)++;
}

/* matrix.sync_mode: auto follows /versions: sliding sync when advertised. */
static void
test_auto_sliding(void)
{
	Fixture f;
	guint notified;

	fixture_init(&f, "auto", VERSIONS_SLIDING);
	fixture_login(&f);
	notified = 0;
	g_signal_connect(f.account, "notify::sync-api", G_CALLBACK(on_sync_api), &notified);
	TH_WAIT_UNTIL(g_strcmp0(lattice_account_get_sync_api(f.account), "sliding") == 0);
	TH_WAIT_UNTIL(f.sliding.requests >= 1);
	TH_WAIT_UNTIL(lattice_room_list_model_lookup(lattice_account_get_rooms(f.account), SLIDING_ROOM) != NULL);
	/* the switch (if it happened after the signal was connected) was announced */
	g_assert_cmpuint(notified, <=, 1);
	g_signal_handlers_disconnect_by_func(f.account, on_sync_api, &notified);
	fixture_clear(&f);
}

/* matrix.sync_mode: auto without the feature stays on /sync v2. */
static void
test_auto_v2(void)
{
	Fixture f;

	fixture_init(&f, "auto", VERSIONS_PLAIN);
	fixture_login(&f);
	TH_WAIT_UNTIL(th_sync_idle(f.th, TH_ALICE_TOKEN));
	TH_WAIT_UNTIL(th_count_prefix(f.th, "GET", "/_matrix/client/versions") >= 1);
	th_spin(100);
	g_assert_cmpstr(lattice_account_get_sync_api(f.account), ==, "v2");
	g_assert_cmpuint(f.sliding.requests, ==, 0);
	fixture_clear(&f);
}

/* An invalid value is reported by the schema and read as auto. */
static void
test_invalid_value(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mode = NULL;

	g_assert_false(lattice_config_set_string(config, "matrix.sync_mode", "sideways", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	mode = lattice_config_get_string(config, "matrix.sync_mode");
	g_assert_cmpstr(mode, ==, "auto");
}

/*
 * test_sliding_presence_poll:
 *
 * Sliding sync brings no presence, so lattice asks for the other person
 * of each direct chat (bounded, every minute; here one round by hand):
 * Bob's GET /presence answer reaches his direct chat's row.  With
 * security.show_presence off nobody is asked.
 */
static void
test_sliding_presence_poll(void)
{
	Fixture f;
	LatticeRoomListItem *row;
	g_autoptr(GError) error = NULL;
	guint asked;
	guint round;

	g_setenv("LATTICE_TEST_PRESENCE_POLL_MS", "200", TRUE);
	fixture_init(&f, "sliding", VERSIONS_SLIDING);
	f.sliding.first = SLIDING_DM_BODY;
	mock_homeserver_add_response(f.th->mock, "GET", "/_matrix/client/v3/presence/" TH_BOB "/status", 200,
	                             "{\"presence\":\"online\",\"status_msg\":\"polled\"}", NULL, NULL);
	fixture_login(&f);
	TH_WAIT_UNTIL((row = lattice_room_list_model_lookup(lattice_account_get_rooms(f.account), DM_ROOM)) != NULL &&
	              (lattice_room_list_item_get_flags(row) & LATTICE_ROOM_FLAGS_DM) != 0);

	/* a round of the poll: Bob's answer reaches his direct chat's row */
	TH_WAIT_UNTIL(lattice_room_list_item_get_presence(row) == LATTICE_PRESENCE_ONLINE);
	g_assert_cmpstr(lattice_room_list_item_get_status_message(row), ==, "polled");
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v3/presence/" TH_BOB), >=, 1);
	/* only the direct chat's other person is asked */
	g_assert_cmpuint(th_count_prefix(f.th, "GET", "/_matrix/client/v3/presence/"), ==,
	                 th_count_prefix(f.th, "GET", "/_matrix/client/v3/presence/" TH_BOB));

	/* not shown: not asked any more */
	g_assert_true(lattice_config_set_boolean(f.config, "security.show_presence", FALSE, &error));
	g_assert_no_error(error);
	/* one may be on its way; a poll that goes on asks every 200 ms */
	for (round = 0; round < 10; round++)
	{
		asked = th_count_prefix(f.th, "GET", "/_matrix/client/v3/presence/");
		th_spin(600);
		if (th_count_prefix(f.th, "GET", "/_matrix/client/v3/presence/") == asked)
			break;
	}
	g_assert_cmpuint(round, <, 10);
	fixture_clear(&f);
	g_unsetenv("LATTICE_TEST_PRESENCE_POLL_MS");
}

/* A room that is not encrypted, read up to $s1, with one message after it
 * and one that mentions alice.  Synapse sends 0 for both counts. */
#define SLIDING_UNREAD_BODY \
	"{\"pos\":\"p1\",\"lists\":{\"all_rooms\":{\"count\":1}},\"rooms\":{\"" SLIDING_ROOM "\":{" \
	"\"name\":\"Sliding Lounge\",\"initial\":true,\"membership\":\"join\"," \
	"\"notification_count\":0,\"highlight_count\":0,\"required_state\":[" \
	"{\"type\":\"m.room.member\",\"state_key\":\"" TH_ALICE "\",\"sender\":\"" TH_ALICE "\",\"event_id\":\"$m1\"," \
	"\"origin_server_ts\":1,\"content\":{\"membership\":\"join\"}}],\"timeline\":[" \
	"{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$s1\",\"origin_server_ts\":1000," \
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"read\"}}," \
	"{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$s2\",\"origin_server_ts\":3000," \
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"not read\"}}," \
	"{\"type\":\"m.room.message\",\"sender\":\"" TH_BOB "\",\"event_id\":\"$s3\",\"origin_server_ts\":3001," \
	"\"content\":{\"msgtype\":\"m.text\",\"body\":\"hey\",\"m.mentions\":{\"user_ids\":[\"" TH_ALICE "\"]}}}]}}," \
	"\"extensions\":{\"receipts\":{\"rooms\":{\"" SLIDING_ROOM "\":{\"type\":\"m.receipt\",\"content\":{" \
	"\"$s1\":{\"m.read\":{\"" TH_ALICE "\":{\"ts\":2000}}}}}}}}}"

/* Over sliding sync the server's counts are 0 whatever is unread: they are
 * made here, in rooms that are not encrypted too, and go with the receipt. */
static void
test_sliding_unread(void)
{
	Fixture f;
	LatticeRoomListItem *item;

	fixture_init(&f, "sliding", VERSIONS_SLIDING);
	f.sliding.first = SLIDING_UNREAD_BODY;
	fixture_login(&f);
	TH_WAIT_UNTIL((item = lattice_room_list_model_lookup(lattice_account_get_rooms(f.account), SLIDING_ROOM)) != NULL);
	TH_WAIT_UNTIL(lattice_room_list_item_get_unread_count(item) == 2);
	g_assert_cmpuint(lattice_room_list_item_get_highlight_count(item), ==, 1);
	g_assert_true(lattice_room_list_item_get_unread(item));

	/* read on another device */
	TH_WAIT_UNTIL(f.sliding.pending != NULL);
	g_signal_handlers_disconnect_by_func(f.sliding.pending, on_pending_finished, &f.sliding);
	th_respond(f.sliding.pending, 200,
	           "{\"pos\":\"p2\",\"extensions\":{\"receipts\":{\"rooms\":{\"" SLIDING_ROOM "\":{\"type\":\"m.receipt\","
	           "\"content\":{\"$s3\":{\"m.read\":{\"" TH_ALICE "\":{\"ts\":4000}}}}}}}}}");
	soup_server_message_unpause(f.sliding.pending);
	g_clear_object(&f.sliding.pending);
	TH_WAIT_UNTIL(!lattice_room_list_item_get_unread(item));
	g_assert_cmpuint(lattice_room_list_item_get_unread_count(item), ==, 0);
	fixture_clear(&f);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/sync-mode/v2-forced", test_v2_forced);
	g_test_add_func("/sync-mode/sliding-forced", test_sliding_forced);
	g_test_add_func("/sync-mode/auto-sliding", test_auto_sliding);
	g_test_add_func("/sync-mode/auto-v2", test_auto_v2);
	g_test_add_func("/sync-mode/invalid-value", test_invalid_value);
	g_test_add_func("/sync-mode/sliding-presence-poll", test_sliding_presence_poll);
	g_test_add_func("/sync-mode/sliding-unread", test_sliding_unread);
	return g_test_run();
}
