/* test-games-bridge.c - games through the sync bridge and the chat controller
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A real MatrixClient against the in-process mock homeserver: a synced
 * game start becomes a GAME row carrying a live LatticeGame, actions
 * from sync move it, this client's actions leave as
 * org.lattice.game.action sends referencing the start, /game sends a
 * start event, an action that arrives before its start is kept for it,
 * and a start this build cannot read gets a row but no game.
 */

#define _GNU_SOURCE
#include "lattice-test-homeserver.h"

#define GAME_ROOM "!games:mock.test"
#define SEND_PREFIX "/_matrix/client/v3/rooms/" GAME_ROOM "/send/"

typedef struct
{
	ThServer       *th;
	LatticeConfig  *config;
	LatticeApp     *app;
	LatticeAccount *account;
	gchar          *dir;
} Fixture;

#define START(id, sender, ts, game) \
	"{\"type\":\"org.lattice.game.start\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"body\":\"Started a game.\",\"game\":\"" game "\"," \
	"\"version\":1,\"players\":[\"@bob:mock.test\",\"@alice:mock.test\"]}}"
#define ACTION(id, sender, ts, target, fields) \
	"{\"type\":\"org.lattice.game.action\",\"event_id\":\"" id "\",\"sender\":\"" sender "\"," \
	"\"origin_server_ts\":" ts ",\"content\":{\"body\":\"move\",\"m.relates_to\":{\"rel_type\":" \
	"\"m.reference\",\"event_id\":\"" target "\"}," fields "}}"

static const gchar initial_sync[] =
	"{\"next_batch\":\"s1\",\"rooms\":{\"join\":{\"" GAME_ROOM "\":{"
	"\"state\":{\"events\":["
	"{\"type\":\"m.room.create\",\"state_key\":\"\",\"sender\":\"@bob:mock.test\",\"event_id\":\"$c\","
	"\"origin_server_ts\":1,\"content\":{\"creator\":\"@bob:mock.test\",\"room_version\":\"11\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@alice:mock.test\",\"sender\":\"@alice:mock.test\","
	"\"event_id\":\"$m1\",\"origin_server_ts\":2,\"content\":{\"membership\":\"join\"}},"
	"{\"type\":\"m.room.member\",\"state_key\":\"@bob:mock.test\",\"sender\":\"@bob:mock.test\","
	"\"event_id\":\"$m2\",\"origin_server_ts\":3,\"content\":{\"membership\":\"join\",\"displayname\":\"Bob\"}}"
	"]},"
	"\"timeline\":{\"events\":["
	START("$game", "@bob:mock.test", "2000", "chess") ","
	START("$odd", "@bob:mock.test", "2001", "tiddlywinks")
	"],\"limited\":false}}}}}";

static void
fixture_init(
	Fixture *f
){
	LatticeAccountManager *manager;

	f->th = th_server_new(FALSE);
	f->config = th_config_new();
	f->app = lattice_app_new(f->config);
	manager = lattice_app_get_accounts(f->app);
	f->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(manager, f->dir);
	lattice_account_manager_use_memory_secrets(manager);
	f->account = th_login(f->th, manager, "alice", "correct horse", TH_ALICE_TOKEN);
	th_push_sync(f->th, TH_ALICE_TOKEN, initial_sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
	th_spin(20);
	th_settle(f->account);
}

static void
fixture_clear(
	Fixture *f
){
	lattice_account_manager_stop_all(lattice_app_get_accounts(f->app));
	g_clear_object(&f->account);
	g_clear_object(&f->app);
	g_clear_object(&f->config);
	g_free(f->dir);
	th_server_free(f->th);
}

/* Pushes one timeline event of the game room. */
static void
push_event(
	Fixture     *f,
	const gchar *batch,
	const gchar *event
){
	g_autofree gchar *sync = g_strdup_printf("{\"next_batch\":\"%s\",\"rooms\":{\"join\":{\"" GAME_ROOM "\":{"
	                                         "\"timeline\":{\"events\":[%s]}}}}}", batch, event);

	th_push_sync(f->th, TH_ALICE_TOKEN, sync);
	TH_WAIT_UNTIL(th_sync_idle(f->th, TH_ALICE_TOKEN));
}

static const MockRequest *
last_send(
	Fixture *f
){
	return th_last_prefix(f->th, "PUT", SEND_PREFIX);
}

static void
test_bridge_chess(void)
{
	Fixture f = { 0 };
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeGame *game;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *fen = NULL;
	guint before;

	fixture_init(&f);
	timeline = lattice_app_get_timeline(f.app, GAME_ROOM);
	g_assert_nonnull(timeline);
	item = lattice_timeline_model_lookup(timeline, "$game", NULL);
	g_assert_nonnull(item);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_GAME);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "Chess: Bob vs @alice:mock.test");
	TH_WAIT_UNTIL(lattice_timeline_item_get_game(item) != NULL);
	game = lattice_timeline_item_get_game(item);
	g_assert_cmpint(lattice_game_get_status(game), ==, LATTICE_GAME_STATUS_WAITING);
	g_assert_cmpint(lattice_game_get_own_seat(game), ==, 1);

	/* a game this build cannot read: a row that says so, no game */
	item = lattice_timeline_model_lookup(timeline, "$odd", NULL);
	g_assert_nonnull(item);
	g_assert_cmpstr(lattice_timeline_item_get_body(item), ==, "Started a game this version of lattice cannot play");
	th_spin(30);
	g_assert_null(lattice_timeline_item_get_game(item));

	/* joining sends an action that refers to the start */
	before = th_count_prefix(f.th, "PUT", SEND_PREFIX);
	g_assert_true(lattice_game_join(game, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", SEND_PREFIX) > before);
	g_assert_nonnull(strstr(last_send(&f)->path, "org.lattice.game.action"));
	g_assert_nonnull(strstr(last_send(&f)->body, "\"join\""));
	g_assert_nonnull(strstr(last_send(&f)->body, "\"$game\""));

	/* the game moves only when the actions come back through sync */
	g_assert_cmpint(lattice_game_get_status(game), ==, LATTICE_GAME_STATUS_WAITING);
	push_event(&f, "s2", ACTION("$j", "@alice:mock.test", "2100", "$game", "\"action\":\"join\""));
	TH_WAIT_UNTIL(lattice_game_get_status(game) == LATTICE_GAME_STATUS_PLAYING);
	/* actions are not rows */
	g_assert_null(lattice_timeline_model_lookup(timeline, "$j", NULL));

	push_event(&f, "s3", ACTION("$e4", "@bob:mock.test", "2200", "$game", "\"action\":\"move\",\"move\":\"e2e4\""));
	TH_WAIT_UNTIL(lattice_game_is_own_turn(game));
	fen = lattice_chess_position_to_fen(lattice_game_chess_get_position(game));
	g_assert_cmpstr(fen, ==, "rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 1");

	before = th_count_prefix(f.th, "PUT", SEND_PREFIX);
	g_assert_true(lattice_game_chess_move(game, "e7e5", &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", SEND_PREFIX) > before);
	g_assert_nonnull(strstr(last_send(&f)->body, "\"e7e5\""));
	g_assert_nonnull(strstr(last_send(&f)->body, "1... e5"));
	fixture_clear(&f);
}

static void
test_bridge_start_and_orphans(void)
{
	Fixture f = { 0 };
	LatticeChatController *controller;
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	LatticeGame *game;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *fen = NULL;
	guint before;

	fixture_init(&f);
	controller = lattice_app_get_chat_controller(f.app, GAME_ROOM);
	timeline = lattice_app_get_timeline(f.app, GAME_ROOM);

	/* /game: an org.lattice.game.start with alice first */
	before = th_count_prefix(f.th, "PUT", SEND_PREFIX);
	g_assert_true(lattice_chat_controller_send_text(controller, "/game battleship @bob:mock.test", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Battleship started");
	TH_WAIT_UNTIL(th_count_prefix(f.th, "PUT", SEND_PREFIX) > before);
	g_assert_nonnull(strstr(last_send(&f)->path, "org.lattice.game.start"));
	g_assert_nonnull(strstr(last_send(&f)->body, "[\"@alice:mock.test\",\"@bob:mock.test\"]"));
	g_assert_nonnull(strstr(last_send(&f)->body, "\"battleship\""));
	/* which of the user's sessions plays, never by its device id */
	g_assert_nonnull(strstr(last_send(&f)->body, "\"session\""));

	/* refused before anything is sent */
	before = th_count_prefix(f.th, "PUT", SEND_PREFIX);
	g_assert_false(lattice_chat_controller_send_text(controller, "/game checkers", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/game chess @a:x @b:x", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chat_controller_send_text(controller, "/game chess nobody", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	th_spin(30);
	g_assert_cmpuint(th_count_prefix(f.th, "PUT", SEND_PREFIX), ==, before);

	/* actions before their start (as back-pagination brings them) wait
	 * for it, and count once it arrives */
	push_event(&f, "s2", ACTION("$j2", "@alice:mock.test", "3100", "$late", "\"action\":\"join\"") ","
	                     ACTION("$d4", "@bob:mock.test", "3200", "$late", "\"action\":\"move\",\"move\":\"d2d4\""));
	push_event(&f, "s3", START("$late", "@bob:mock.test", "3000", "chess"));
	TH_WAIT_UNTIL(lattice_timeline_model_lookup(timeline, "$late", NULL) != NULL);
	item = lattice_timeline_model_lookup(timeline, "$late", NULL);
	TH_WAIT_UNTIL(lattice_timeline_item_get_game(item) != NULL);
	game = lattice_timeline_item_get_game(item);
	TH_WAIT_UNTIL(lattice_game_get_n_actions(game) == 2);
	fen = lattice_chess_position_to_fen(lattice_game_chess_get_position(game));
	g_assert_cmpstr(fen, ==, "rnbqkbnr/pppppppp/8/8/3P4/8/PPP1PPPP/RNBQKBNR b KQkq - 0 1");

	/* hostile actions: no relation, a relation elsewhere, junk */
	push_event(&f, "s4", "{\"type\":\"org.lattice.game.action\",\"event_id\":\"$x1\",\"sender\":\"@bob:mock.test\","
	                     "\"origin_server_ts\":3300,\"content\":{\"action\":\"move\",\"move\":\"e7e5\"}},"
	                     ACTION("$x2", "@bob:mock.test", "3400", "$nothing", "\"action\":\"resign\"") ","
	                     ACTION("$x3", "@mallory:mock.test", "3500", "$late", "\"action\":\"resign\""));
	th_spin(30);
	g_assert_cmpint(lattice_game_get_status(game), ==, LATTICE_GAME_STATUS_PLAYING);
	g_assert_cmpuint(lattice_game_get_n_actions(game), ==, 2);
	fixture_clear(&f);
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/games/bridge/chess", test_bridge_chess);
	g_test_add_func("/games/bridge/start-and-orphans", test_bridge_start_and_orphans);

	return g_test_run();
}
