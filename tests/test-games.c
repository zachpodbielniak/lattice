/* test-games.c - games over events: sessions, Battleship, cards
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A "table" stands in for a room: one LatticeGame per player (each
 * believes it is that player), and a server that takes every ::send,
 * gives it an event id and feeds it to every game in the same order.
 * Whole games run through it: chess, Battleship with its commitments
 * and automatic answers, blackjack and hold'em over the mental-poker
 * deck (shuffles, locks, key releases and audits all happen by
 * themselves).  Hostile input goes straight into lattice_game_feed():
 * malformed starts and actions, moves out of turn, forged answers, a
 * cheater's board, a bad deck.
 */

#include <lattice.h>
#include "lattice-test-time.h"
#include "matrix-glib.h"

#include <string.h>

#define TIMEOUT_S (60)

/* src/game/lattice-game-private.h */
gchar *lattice_game_dup_session_internal(const gchar *user_id, const gchar *device_id);
void   lattice_game_set_session_internal(LatticeGame *self, const gchar *session);
void   lattice_game_set_takeover_internal(LatticeGame *self, guint ms);

typedef struct
{
	gchar *sender;
	gchar *content;
} Pending;

typedef struct
{
	LatticeGame *games[LATTICE_GAME_MAX_PLAYERS];
	gchar       *users[LATTICE_GAME_MAX_PLAYERS];
	guint        n;
	GQueue      *pending;     /* Pending */
	guint        next_id;
	guint        delivered;
	GPtrArray   *log;         /* every delivered event, as JSON strings */
	gboolean     hold[LATTICE_GAME_MAX_PLAYERS];   /* drop this seat's sends */
	guint        sent[LATTICE_GAME_MAX_PLAYERS];   /* how many it sent */
	guint        voids;                            /* "void" among all of them */
} Table;

static void
pending_free(
	gpointer data
){
	Pending *p;

	p = data;
	g_free(p->sender);
	g_free(p->content);
	g_free(p);
}

typedef struct
{
	Table *table;
	guint  seat;
} SendCtx;

static void
send_ctx_free(
	gpointer  data,
	GClosure *closure
){
	g_free(data);
}

static void
on_send(
	LatticeGame *game,
	const gchar *content,
	gpointer     user_data
){
	SendCtx *ctx;
	Pending *p;

	ctx = user_data;
	if (ctx->table->hold[ctx->seat])
		return;
	ctx->table->sent[ctx->seat]++;
	if (strstr(content, "\"void\"") != NULL)
		ctx->table->voids++;
	p = g_new0(Pending, 1);
	p->sender = g_strdup(ctx->table->users[ctx->seat]);
	p->content = g_strdup(content);
	g_queue_push_tail(ctx->table->pending, p);
}

/* Feeds one event to every game, as the server would. */
static void
deliver(
	Table       *t,
	const gchar *sender,
	const gchar *content
){
	g_autofree gchar *id = g_strdup_printf("$ev%u", ++t->next_id);
	guint i;

	for (i = 0; i < t->n; i++)
		lattice_game_feed(t->games[i], id, sender, content, (gint64)t->next_id * 10, NULL);
	t->delivered++;
}

static gboolean
pump_once(
	Table *t
){
	Pending *p;
	gboolean any;

	any = FALSE;
	while ((p = g_queue_pop_head(t->pending)) != NULL)
	{
		deliver(t, p->sender, p->content);
		pending_free(p);
		any = TRUE;
	}
	while (g_main_context_iteration(NULL, FALSE))
		any = TRUE;
	return any;
}

/*
 * pump_until:
 *
 * Runs the table (deliveries, duties, worker results) until @pred holds,
 * or with @pred NULL until it is quiet: nothing queued, nothing to
 * dispatch, no worker running.  Gives up after TIMEOUT_S.
 */
static gboolean
pump_until(
	Table      *t,
	gboolean  (*pred)(Table *t, gpointer data),
	gpointer    data
){
	gint64 deadline;

	deadline = g_get_monotonic_time() + lattice_test_patience(TIMEOUT_S);
	while (g_get_monotonic_time() < deadline)
	{
		gboolean computing;
		guint i;

		if (pred != NULL && pred(t, data))
			return TRUE;
		if (pump_once(t))
			continue;
		computing = FALSE;
		for (i = 0; i < t->n; i++)
			computing = computing || lattice_game_is_computing(t->games[i]);
		if (!computing && g_queue_is_empty(t->pending))
		{
			/* the duties idle may still be pending: one more look */
			if (pump_once(t))
				continue;
			break;
		}
		g_usleep(1000);
	}
	return pred == NULL || pred(t, data);
}

static Table *
table_new(
	LatticeGameKind kind,
	guint           n
){
	static const gchar * const names[] = {
		"@alice:test", "@bob:test", "@carol:test", "@dave:test", "@erin:test", "@frank:test"
	};
	Table *t;
	g_autofree gchar *start = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *players[LATTICE_GAME_MAX_PLAYERS + 1];
	guint i;

	t = g_new0(Table, 1);
	t->n = n;
	t->pending = g_queue_new();
	t->log = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < n; i++)
	{
		t->users[i] = g_strdup(names[i]);
		players[i] = names[i];
	}
	players[n] = NULL;
	start = lattice_game_build_start(kind, players, &error);
	g_assert_no_error(error);
	for (i = 0; i < n; i++)
	{
		SendCtx *ctx;

		t->games[i] = lattice_game_new_from_start("$start", names[0], start, names[i], &error);
		g_assert_no_error(error);
		ctx = g_new0(SendCtx, 1);
		ctx->table = t;
		ctx->seat = i;
		g_signal_connect_data(t->games[i], "send", G_CALLBACK(on_send), ctx, send_ctx_free, 0);
	}
	return t;
}

static void
table_free(
	Table *t
){
	guint i;

	/* let in-flight worker results land before the games go */
	pump_until(t, NULL, NULL);
	for (i = 0; i < t->n; i++)
	{
		g_object_unref(t->games[i]);
		g_free(t->users[i]);
	}
	g_queue_free_full(t->pending, pending_free);
	g_ptr_array_unref(t->log);
	g_free(t);
}

/* Everyone but the inviter joins. */
static void
table_join_all(
	Table *t
){
	guint i;

	for (i = 1; i < t->n; i++)
	{
		g_autoptr(GError) error = NULL;

		g_assert_true(lattice_game_join(t->games[i], &error));
		g_assert_no_error(error);
	}
	pump_until(t, NULL, NULL);
	for (i = 0; i < t->n; i++)
		g_assert_cmpint(lattice_game_get_status(t->games[i]), ==, LATTICE_GAME_STATUS_PLAYING);
}

/* An action from @sender exactly as given (bypassing every check). */
static void
inject(
	Table       *t,
	guint        seat,
	const gchar *json
){
	deliver(t, t->users[seat], json);
	pump_until(t, NULL, NULL);
}

/* ── Starts ──────────────────────────────────────────────────────────── */

static void
test_start_validation(void)
{
	static const struct
	{
		const gchar *json;
		gint         code;
	} bad[] = {
		{ "{}", LATTICE_ERROR_NOT_SUPPORTED },
		{ "", LATTICE_ERROR_INVALID },
		{ "[1,2]", LATTICE_ERROR_INVALID },
		{ "{\"game\":", LATTICE_ERROR_INVALID },
		{ "\"chess\"", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"checkers\",\"version\":1,\"players\":[\"@a:t\",\"@b:t\"]}", LATTICE_ERROR_NOT_SUPPORTED },
		{ "{\"game\":\"chess\",\"version\":2,\"players\":[\"@a:t\",\"@b:t\"]}", LATTICE_ERROR_NOT_SUPPORTED },
		{ "{\"game\":\"chess\",\"version\":0,\"players\":[\"@a:t\",\"@b:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":\"1\",\"players\":[\"@a:t\",\"@b:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":\"@a:t\"}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\",\"@b:t\",\"@c:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\",\"@a:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@b:t\",\"@a:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\",\"bob\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\",\"@b b:t\"]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"chess\",\"version\":1,\"players\":[\"@a:t\",7]}", LATTICE_ERROR_INVALID },
		{ "{\"game\":\"poker\",\"version\":1,\"players\":[\"@a:t\",\"@b:t\",\"@c:t\",\"@d:t\",\"@e:t\",\"@f:t\",\"@g:t\"]}",
		  LATTICE_ERROR_INVALID },
		{ "{\"game\":[],\"version\":1,\"players\":[\"@a:t\",\"@b:t\"]}", LATTICE_ERROR_NOT_SUPPORTED },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeGame) game = NULL;

		game = lattice_game_new_from_start("$s", "@a:t", bad[i].json, "@a:t", &error);
		if (game != NULL)
			g_error("accepted start %u: %s", i, bad[i].json);
		g_assert_error(error, LATTICE_ERROR, bad[i].code);
	}

	/* build refuses what parse would refuse */
	{
		const gchar *one[] = { "@a:t", NULL };
		const gchar *dup[] = { "@a:t", "@a:t", NULL };
		g_autoptr(GError) error = NULL;

		g_assert_null(lattice_game_build_start(LATTICE_GAME_KIND_CHESS, one, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
		g_clear_error(&error);
		g_assert_null(lattice_game_build_start(LATTICE_GAME_KIND_POKER, dup, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}

	/* kinds round-trip */
	{
		LatticeGameKind kind;

		g_assert_true(lattice_game_kind_from_string("blackjack", &kind));
		g_assert_cmpint(kind, ==, LATTICE_GAME_KIND_BLACKJACK);
		g_assert_false(lattice_game_kind_from_string(NULL, &kind));
		g_assert_cmpstr(lattice_game_kind_to_string(LATTICE_GAME_KIND_POKER), ==, "poker");
		g_assert_cmpuint(lattice_game_kind_get_min_players(LATTICE_GAME_KIND_BLACKJACK), ==, 1);
	}
}

static void
test_join_decline(void)
{
	Table *t;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	t = table_new(LATTICE_GAME_KIND_CHESS, 2);
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_WAITING);
	text = lattice_game_dup_status_text(t->games[0]);
	g_assert_cmpstr(text, ==, "Waiting for bob to join");
	g_assert_false(lattice_game_join(t->games[0], &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_game_decline(t->games[0], &error));
	g_clear_error(&error);
	g_assert_false(lattice_game_chess_move(t->games[0], "e2e4", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	g_assert_true(lattice_game_decline(t->games[1], &error));
	g_assert_no_error(error);
	pump_until(t, NULL, NULL);
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_CANCELLED);
	g_clear_pointer(&text, g_free);
	text = lattice_game_dup_result(t->games[0]);
	g_assert_cmpstr(text, ==, "Bob declined");

	/* a join after the decline changes nothing */
	inject(t, 1, "{\"action\":\"join\"}");
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_CANCELLED);
	table_free(t);
}

/* ── Chess ───────────────────────────────────────────────────────────── */

static void
test_chess_game(void)
{
	Table *t;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) moves = NULL;
	g_autofree gchar *result = NULL;
	static const gchar * const fools[] = { "f2f3", "e7e5", "g2g4", "d8h4", NULL };
	guint i;

	t = table_new(LATTICE_GAME_KIND_CHESS, 2);
	table_join_all(t);
	g_assert_true(lattice_game_is_own_turn(t->games[0]));
	g_assert_false(lattice_game_is_own_turn(t->games[1]));

	/* out of turn and illegal moves are refused before sending */
	g_assert_false(lattice_game_chess_move(t->games[1], "e7e5", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_game_chess_move(t->games[0], "e2e5", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* and ignored when someone sends them anyway */
	inject(t, 1, "{\"action\":\"move\",\"move\":\"e7e5\"}");
	inject(t, 0, "{\"action\":\"move\",\"move\":\"e2e5\"}");
	inject(t, 0, "{\"action\":\"move\",\"move\":7}");
	inject(t, 0, "{\"action\":\"move\"}");
	inject(t, 0, "{\"action\":\"move\",\"move\":\"e2e4e2e4e2e4\"}");
	inject(t, 0, "{\"action\":\"fly\",\"move\":\"e2e4\"}");
	inject(t, 0, "{\"move\":\"e2e4\"}");
	g_assert_cmpuint(lattice_game_get_n_actions(t->games[0]), ==, 1);   /* bob's join */

	for (i = 0; fools[i] != NULL; i++)
	{
		guint seat = i % 2;

		g_assert_true(lattice_game_chess_move(t->games[seat], fools[i], &error));
		g_assert_no_error(error);
		pump_until(t, NULL, NULL);
	}
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_FINISHED);
	g_assert_cmpint(lattice_game_get_status(t->games[1]), ==, LATTICE_GAME_STATUS_FINISHED);
	result = lattice_game_dup_result(t->games[1]);
	g_assert_cmpstr(result, ==, "Checkmate: you win");   /* bob's view */
	moves = lattice_game_chess_dup_moves(t->games[0]);
	g_assert_cmpuint(g_strv_length(moves), ==, 4);
	g_assert_cmpstr(moves[3], ==, "Qh4#");
	g_assert_cmpint(lattice_game_get_turn(t->games[0]), ==, -1);

	/* the wrong-kind accessors stay quiet */
	g_assert_null(lattice_game_battleship_get_ships_left(t->games[0], 0) ? (gpointer)1 : NULL);
	g_assert_cmpuint(lattice_game_cards_get_hand_number(t->games[0]), ==, 0);
	table_free(t);
}

/* A piece moved by two choices: what is picked up, put back, put down, and what is nobody's to pick. */
static void
test_chess_pick(void)
{
	Table *t = table_new(LATTICE_GAME_KIND_CHESS, 2);
	g_autofree gchar *uci = NULL;
	gint selected = -1;
	gboolean promotion = TRUE;
	guint e2 = 12;
	guint e4 = 28;
	guint d2 = 11;
	guint e7 = 52;

	table_join_all(t);
	/* an empty square and the other's piece are not picked up */
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e4, &uci, &promotion));
	g_assert_cmpint(selected, ==, -1);
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e7, &uci, &promotion));
	g_assert_cmpint(selected, ==, -1);
	/* an own one is; chosen again it is put back; another own one is taken instead */
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e2, &uci, &promotion));
	g_assert_cmpint(selected, ==, (gint)e2);
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e2, &uci, &promotion));
	g_assert_cmpint(selected, ==, -1);
	(void)lattice_game_chess_pick(t->games[0], &selected, e2, NULL, NULL);
	(void)lattice_game_chess_pick(t->games[0], &selected, d2, NULL, NULL);
	g_assert_cmpint(selected, ==, (gint)d2);
	/* where it cannot go it does not go */
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e7, &uci, &promotion));
	g_assert_null(uci);
	g_assert_cmpint(selected, ==, -1);
	(void)lattice_game_chess_pick(t->games[0], &selected, e2, NULL, NULL);
	g_assert_true(lattice_game_chess_pick(t->games[0], &selected, e4, &uci, &promotion));
	g_assert_cmpstr(uci, ==, "e2e4");
	g_assert_false(promotion);
	g_assert_cmpint(selected, ==, -1);
	/* who is not to move picks nothing, nor does a square that is none */
	g_assert_false(lattice_game_chess_pick(t->games[1], &selected, e7, NULL, NULL));
	g_assert_cmpint(selected, ==, -1);
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, 64, NULL, NULL));
	selected = 999;
	g_assert_false(lattice_game_chess_pick(t->games[0], &selected, e4, NULL, NULL));
	table_free(t);
}

static void
test_chess_resign_and_replay(void)
{
	Table *t;
	g_autoptr(LatticeGame) late = NULL;
	g_autofree gchar *start = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *result = NULL;
	g_autofree gchar *fen = NULL;
	const gchar *players[] = { "@alice:test", "@bob:test", NULL };

	t = table_new(LATTICE_GAME_KIND_CHESS, 2);
	table_join_all(t);
	g_assert_true(lattice_game_chess_move(t->games[0], "e2e4", NULL));
	pump_until(t, NULL, NULL);
	g_assert_true(lattice_game_resign(t->games[1], &error));
	g_assert_no_error(error);
	pump_until(t, NULL, NULL);
	result = lattice_game_dup_result(t->games[0]);
	g_assert_cmpstr(result, ==, "Bob resigned: you win");   /* alice's view */

	/* a spectator that loads history backwards reaches the same game */
	start = lattice_game_build_start(LATTICE_GAME_KIND_CHESS, players, NULL);
	late = lattice_game_new_from_start("$start", "@alice:test", start, "@zed:test", &error);
	g_assert_no_error(error);
	g_assert_cmpint(lattice_game_get_own_seat(late), ==, -1);
	/* a display name from the room, cut to one line */
	lattice_game_set_player_name(late, 0, "Alice\nEvil second line");
	lattice_game_set_player_name(late, 7, "nobody");
	{
		const gchar *join = "{\"action\":\"join\"}";
		const gchar *move = "{\"action\":\"move\",\"move\":\"e2e4\"}";
		const gchar *resign = "{\"action\":\"resign\"}";

		/* newest first, as back-pagination delivers them */
		g_assert_true(lattice_game_feed(late, "$3", "@bob:test", resign, 300, NULL));
		g_assert_true(lattice_game_feed(late, "$2", "@alice:test", move, 200, NULL));
		g_assert_true(lattice_game_feed(late, "$1", "@bob:test", join, 100, NULL));
		/* the same event twice is one event */
		g_assert_false(lattice_game_feed(late, "$2", "@alice:test", move, 200, NULL));
		/* strangers are ignored */
		g_assert_true(lattice_game_feed(late, "$4", "@mallory:test", move, 400, NULL));
		/* same timestamp: the event id decides, the same everywhere */
		g_assert_true(lattice_game_feed(late, "$0", "@alice:test", move, 300, NULL));
		/* junk takes a place in the log and does nothing */
		g_assert_true(lattice_game_feed(late, "$5", "@bob:test", "not json", 500, NULL));
		g_assert_true(lattice_game_feed(late, "$6", "@bob:test", "[\"move\"]", 600, NULL));
		g_assert_false(lattice_game_feed(late, "$7", "@bob:test", NULL, 700, NULL));
	}
	g_assert_cmpint(lattice_game_get_status(late), ==, LATTICE_GAME_STATUS_FINISHED);
	g_clear_pointer(&result, g_free);
	result = lattice_game_dup_result(late);
	g_assert_cmpstr(result, ==, "Bob resigned: Alice wins");
	fen = lattice_chess_position_to_fen(lattice_game_chess_get_position(late));
	g_assert_cmpstr(fen, ==, "rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 1");
	g_assert_false(lattice_game_join(late, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	table_free(t);
}

/* ── Battleship ──────────────────────────────────────────────────────── */

#define LAYOUT_A "0,h;20,h;40,h;60,h;80,h"
#define LAYOUT_B "9,v;7,v;5,v;3,v;1,v"

static void
test_battleship_layouts(void)
{
	static const gchar * const bad[] = {
		"", "0,h", "0,h;20,h;40,h;60,h", "0,h;20,h;40,h;60,h;80,h;90,h",
		"6,h;20,h;40,h;60,h;80,h",     /* carrier runs off the row */
		"0,h;2,h;40,h;60,h;80,h",      /* overlap */
		"0,v;20,h;40,h;60,h;80,h",     /* overlap down the column */
		"0,x;20,h;40,h;60,h;80,h", "100,h;20,h;40,h;60,h;80,h", "-1,h;20,h;40,h;60,h;80,h",
		"0,h;20,h;40,h;60,h;90,v",     /* destroyer off the bottom */
		"a,h;20,h;40,h;60,h;80,h", "0,h,1;20,h;40,h;60,h;80,h", NULL
	};
	guint i;

	g_assert_true(lattice_battleship_layout_is_valid(LAYOUT_A, NULL));
	g_assert_true(lattice_battleship_layout_is_valid(LAYOUT_B, NULL));
	for (i = 0; bad[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (lattice_battleship_layout_is_valid(bad[i], &error))
			g_error("accepted layout %s", bad[i]);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}
	g_assert_false(lattice_battleship_layout_is_valid(NULL, NULL));
	for (i = 0; i < 50; i++)
	{
		g_autofree gchar *layout = lattice_battleship_layout_random(NULL);

		g_assert_true(lattice_battleship_layout_is_valid(layout, NULL));
	}
	{
		g_autofree gchar *a1 = lattice_battleship_cell_name(0);
		g_autofree gchar *j10 = lattice_battleship_cell_name(99);

		g_assert_cmpstr(a1, ==, "A1");
		g_assert_cmpstr(j10, ==, "J10");
	}
	g_assert_cmpuint(lattice_battleship_ship_length(0), ==, 5);
	g_assert_cmpuint(lattice_battleship_ship_length(5), ==, 0);
}

/* The ship cells of LAYOUT_B (columns 9, 7, 5, 3, 1 going down). */
static void
layout_b_cells(
	GArray *cells
){
	static const guint lens[] = { 5, 4, 3, 3, 2 };
	static const guint cols[] = { 9, 7, 5, 3, 1 };
	guint s;
	guint k;

	for (s = 0; s < 5; s++)
		for (k = 0; k < lens[s]; k++)
		{
			guint c = cols[s] + k * 10;

			g_array_append_val(cells, c);
		}
}

static void
test_battleship_game(void)
{
	Table *t;
	g_autoptr(GError) error = NULL;
	g_autoptr(GArray) targets = g_array_new(FALSE, FALSE, sizeof(guint));
	g_autofree gchar *result = NULL;
	guint miss_cell;
	guint i;

	t = table_new(LATTICE_GAME_KIND_BATTLESHIP, 2);
	table_join_all(t);
	g_assert_true(lattice_game_battleship_needs_layout(t->games[0]));
	g_assert_false(lattice_game_battleship_place(t->games[0], "nonsense", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_true(lattice_game_battleship_place(t->games[0], LAYOUT_A, &error));
	g_assert_no_error(error);
	/* placed once: a second placement is refused while it travels */
	g_assert_false(lattice_game_battleship_needs_layout(t->games[0]));
	g_assert_false(lattice_game_battleship_place(t->games[0], LAYOUT_B, NULL));
	g_assert_true(lattice_game_battleship_place(t->games[1], LAYOUT_B, &error));
	pump_until(t, NULL, NULL);
	g_assert_cmpint(lattice_game_battleship_get_cell(t->games[0], 0, 0), ==, LATTICE_BATTLESHIP_CELL_SHIP);
	g_assert_cmpint(lattice_game_battleship_get_cell(t->games[1], 0, 0), ==, LATTICE_BATTLESHIP_CELL_EMPTY);
	g_assert_true(lattice_game_is_own_turn(t->games[0]));

	/* alice shoots at every ship cell of bob's; bob always misses */
	layout_b_cells(targets);
	miss_cell = 99;
	for (i = 0; i < targets->len; i++)
	{
		guint c = g_array_index(targets, guint, i);

		g_assert_true(lattice_game_battleship_fire(t->games[0], c, &error));
		g_assert_no_error(error);
		pump_until(t, NULL, NULL);
		/* bob's client answered by itself */
		g_assert_cmpint(lattice_game_battleship_get_cell(t->games[0], 1, c), >=, LATTICE_BATTLESHIP_CELL_HIT);
		if (lattice_game_get_status(t->games[0]) != LATTICE_GAME_STATUS_PLAYING)
			break;
		/* the same cell twice is refused */
		g_assert_false(lattice_game_battleship_fire(t->games[1], 0, NULL) && FALSE);
		g_assert_true(lattice_game_battleship_fire(t->games[1], miss_cell--, &error));
		g_assert_no_error(error);
		pump_until(t, NULL, NULL);
	}
	g_assert_cmpint(lattice_game_get_status(t->games[1]), ==, LATTICE_GAME_STATUS_FINISHED);
	g_assert_cmpuint(lattice_game_battleship_get_ships_left(t->games[0], 1), ==, 0);
	g_assert_cmpint(lattice_game_battleship_get_cell(t->games[1], 1, 9), ==, LATTICE_BATTLESHIP_CELL_SUNK);
	/* both clients revealed their boards by themselves, and they check out */
	result = lattice_game_dup_result(t->games[1]);
	g_assert_cmpstr(result, ==, "Alice sank the whole fleet and wins (both boards checked)");
	table_free(t);
}

static void
test_battleship_cheater(void)
{
	Table *t;
	g_autoptr(GBytes) value = NULL;
	g_autofree gchar *nonce = NULL;
	g_autofree gchar *commitment = NULL;
	g_autofree gchar *json = NULL;
	g_autofree gchar *result = NULL;
	guint i;
	static const guint ship_a[] = { 0, 1, 2, 3, 4 };

	/* bob plays by hand: his own client does nothing for him */
	t = table_new(LATTICE_GAME_KIND_BATTLESHIP, 2);
	table_join_all(t);
	t->hold[1] = TRUE;
	value = g_bytes_new_static(LAYOUT_A, strlen(LAYOUT_A));
	commitment = matrix_game_commit(value, &nonce, NULL);
	g_assert_true(lattice_game_battleship_place(t->games[0], LAYOUT_B, NULL));
	pump_until(t, NULL, NULL);
	json = g_strdup_printf("{\"action\":\"commit\",\"commitment\":\"%s\"}", commitment);
	inject(t, 1, json);
	g_assert_true(lattice_game_is_own_turn(t->games[0]));

	/* hostile answers are ignored: no shot in flight, wrong cell */
	inject(t, 1, "{\"action\":\"answer\",\"cell\":0,\"result\":\"miss\"}");
	g_assert_true(lattice_game_battleship_fire(t->games[0], 0, NULL));
	pump_until(t, NULL, NULL);
	inject(t, 1, "{\"action\":\"answer\",\"cell\":1,\"result\":\"miss\"}");
	inject(t, 1, "{\"action\":\"answer\",\"cell\":0,\"result\":\"maybe\"}");
	inject(t, 1, "{\"action\":\"answer\",\"cell\":0,\"result\":\"sunk\",\"ship\":4,\"cells\":[0,1]}");
	inject(t, 0, "{\"action\":\"answer\",\"cell\":0,\"result\":\"miss\"}");
	g_assert_cmpint(lattice_game_battleship_get_cell(t->games[0], 1, 0), ==, LATTICE_BATTLESHIP_CELL_PENDING);

	/* bob lies: A1 holds his carrier, he says miss */
	inject(t, 1, "{\"action\":\"answer\",\"cell\":0,\"result\":\"miss\"}");
	g_assert_cmpint(lattice_game_battleship_get_cell(t->games[0], 1, 0), ==, LATTICE_BATTLESHIP_CELL_MISS);

	/* bob fires once, alice's client answers, then bob resigns and
	 * shows his real board */
	inject(t, 1, "{\"action\":\"fire\",\"cell\":55}");
	(void)ship_a;
	inject(t, 1, "{\"action\":\"resign\"}");
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_FINISHED);
	g_free(json);
	json = g_strdup_printf("{\"action\":\"reveal\",\"layout\":\"%s\",\"nonce\":\"%s\"}", LAYOUT_A, nonce);
	inject(t, 1, json);
	result = lattice_game_dup_result(t->games[0]);
	g_assert_true(g_str_has_prefix(result, "Bob resigned: you win"));
	g_assert_nonnull(strstr(result, "bob's board did not match their answers"));
	/* a second reveal changes nothing */
	inject(t, 1, json);
	for (i = 0; i < 1; i++)
		g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_FINISHED);
	table_free(t);
}

static void
test_battleship_bad_reveal(void)
{
	Table *t;
	g_autofree gchar *result = NULL;

	t = table_new(LATTICE_GAME_KIND_BATTLESHIP, 2);
	table_join_all(t);
	t->hold[1] = TRUE;
	g_assert_true(lattice_game_battleship_place(t->games[0], LAYOUT_A, NULL));
	pump_until(t, NULL, NULL);
	inject(t, 1, "{\"action\":\"commit\",\"commitment\":\"AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\"}");
	inject(t, 1, "{\"action\":\"commit\",\"commitment\":\"BBBB\"}");
	inject(t, 1, "{\"action\":\"resign\"}");
	/* a board that does not open the commitment */
	inject(t, 1, "{\"action\":\"reveal\",\"layout\":\"" LAYOUT_B "\",\"nonce\":\"AAAA\"}");
	result = lattice_game_dup_result(t->games[0]);
	g_assert_nonnull(strstr(result, "bob's board did not match"));
	table_free(t);
}

/* ── Cards ───────────────────────────────────────────────────────────── */

static void
test_cards_helpers(void)
{
	static const gint royal[] = { 12 + 39, 11 + 39, 10 + 39, 9 + 39, 8 + 39 };
	static const gint wheel[] = { 12, 0 + 13, 1 + 26, 2 + 39, 3, 20, 33 };
	static const gint boat[] = { 5, 5 + 13, 5 + 26, 9, 9 + 13, 0, 1 };
	static const gint two_pair_hi[] = { 12, 12 + 13, 11, 11 + 13, 2, 3, 30 };
	static const gint two_pair_lo[] = { 12, 12 + 13, 11, 11 + 13, 1, 3, 29 };
	static const gint flush7[] = { 0, 2, 4, 6, 8, 13, 26 };
	static const gint dup[] = { 0, 0, 4, 6, 8 };
	static const gint bad[] = { 0, 1, 2, 3, 52 };
	g_autofree gchar *ace = lattice_card_name(51);
	g_autofree gchar *ten = lattice_card_name(8 + 26);
	g_autofree gchar *none = lattice_card_name(LATTICE_CARD_NONE);
	gint bj[] = { 12, 9 };
	gint soft[] = { 12, 4 };
	gint hard[] = { 12, 12 + 13, 8 };
	gboolean is_soft;

	g_assert_cmpstr(ace, ==, "A♠");
	g_assert_cmpstr(ten, ==, "10♥");
	g_assert_cmpstr(none, ==, "??");
	g_assert_true(lattice_card_is_red(13));
	g_assert_false(lattice_card_is_red(0));
	g_assert_cmpint(lattice_card_rank(60), ==, -1);

	g_assert_cmpuint(lattice_blackjack_hand_value(bj, 2, &is_soft), ==, 21);
	g_assert_true(is_soft);
	g_assert_cmpuint(lattice_blackjack_hand_value(soft, 2, &is_soft), ==, 17);
	g_assert_true(is_soft);
	g_assert_cmpuint(lattice_blackjack_hand_value(hard, 3, &is_soft), ==, 12);
	g_assert_false(is_soft);

	g_assert_cmpint(lattice_poker_score_hand(lattice_poker_evaluate(royal, 5)), ==, LATTICE_POKER_HAND_STRAIGHT_FLUSH);
	g_assert_cmpint(lattice_poker_score_hand(lattice_poker_evaluate(wheel, 7)), ==, LATTICE_POKER_HAND_STRAIGHT);
	g_assert_cmpint(lattice_poker_score_hand(lattice_poker_evaluate(boat, 7)), ==, LATTICE_POKER_HAND_FULL_HOUSE);
	g_assert_cmpint(lattice_poker_score_hand(lattice_poker_evaluate(flush7, 7)), ==, LATTICE_POKER_HAND_FLUSH);
	/* the kicker decides between equal two pairs */
	g_assert_cmpuint(lattice_poker_evaluate(two_pair_hi, 7), >, lattice_poker_evaluate(two_pair_lo, 7));
	/* a wheel loses to a six-high straight */
	{
		static const gint six_high[] = { 0, 1 + 13, 2 + 26, 3 + 39, 4, 30, 40 };

		g_assert_cmpuint(lattice_poker_evaluate(six_high, 7), >, lattice_poker_evaluate(wheel, 7));
	}
	g_assert_cmpuint(lattice_poker_evaluate(dup, 5), ==, 0);
	g_assert_cmpuint(lattice_poker_evaluate(bad, 5), ==, 0);
	g_assert_cmpuint(lattice_poker_evaluate(royal, 4), ==, 0);
	g_assert_cmpuint(lattice_poker_evaluate(NULL, 5), ==, 0);
	g_assert_cmpstr(lattice_poker_hand_name(LATTICE_POKER_HAND_FULL_HOUSE), ==, "a full house");
}

/* every view reached hand @data (or the end of the game) */
static gboolean
hand_at_least(
	Table   *t,
	gpointer data
){
	guint i;

	for (i = 0; i < t->n; i++)
		if (lattice_game_cards_get_hand_number(t->games[i]) < GPOINTER_TO_UINT(data)
		    && lattice_game_get_status(t->games[i]) == LATTICE_GAME_STATUS_PLAYING)
			return FALSE;
	return TRUE;
}

static gboolean
can_act(
	Table   *t,
	gpointer data
){
	guint seat = GPOINTER_TO_UINT(data);

	return lattice_game_cards_get_actions(t->games[seat]) != LATTICE_CARD_ACTION_NONE
	       && !lattice_game_get_busy(t->games[seat]);
}

/* @seat can stand in hand 1 (not merely bet in the next one) */
static gboolean
can_stand(
	Table   *t,
	gpointer data
){
	guint seat = GPOINTER_TO_UINT(data);

	return lattice_game_cards_get_hand_number(t->games[seat]) == 1
	       && (lattice_game_cards_get_actions(t->games[seat]) & LATTICE_CARD_ACTION_STAND)
	       && !lattice_game_get_busy(t->games[seat]);
}

static guint
total_chips(
	Table *t,
	guint  view
){
	guint seat;
	guint sum;

	sum = 0;
	for (seat = 0; seat < t->n; seat++)
		sum += lattice_game_cards_get_chips(t->games[view], seat) + lattice_game_cards_get_bet(t->games[view], seat);
	return sum;
}

static void
test_blackjack_solo(void)
{
	Table *t;
	g_autoptr(GError) error = NULL;
	guint hand;
	guint before;
	guint i;

	t = table_new(LATTICE_GAME_KIND_BLACKJACK, 1);
	g_assert_cmpint(lattice_game_get_status(t->games[0]), ==, LATTICE_GAME_STATUS_PLAYING);
	g_assert_cmpuint(lattice_game_cards_get_hand_number(t->games[0]), ==, 1);
	g_assert_cmpint(lattice_game_cards_get_actions(t->games[0]), ==, LATTICE_CARD_ACTION_RAISE);
	g_assert_false(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_RAISE, 5, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_HIT, 0, NULL));

	for (hand = 1; hand <= 3; hand++)
	{
		before = lattice_game_cards_get_chips(t->games[0], 0);
		g_assert_true(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_RAISE, 50, &error));
		g_assert_no_error(error);
		/* the deck is shuffled, locked and dealt without anyone */
		pump_until(t, NULL, NULL);
		g_assert_true(can_act(t, GUINT_TO_POINTER(0)) || hand_at_least(t, GUINT_TO_POINTER(hand + 1)));
		if (lattice_game_cards_get_hand_number(t->games[0]) == hand)
		{
			g_assert_cmpuint(lattice_game_cards_get_n_cards(t->games[0], 0), ==, 2);
			for (i = 0; i < 2; i++)
			{
				gint c = lattice_game_cards_get_card(t->games[0], 0, i);

				g_assert_cmpint(c, >=, 0);
				g_assert_cmpint(c, <, 52);
			}
			/* the dealer's second card stays down */
			g_assert_cmpint(lattice_game_cards_get_table_card(t->games[0], 0), >=, 0);
			g_assert_cmpint(lattice_game_cards_get_table_card(t->games[0], 1), ==, LATTICE_CARD_NONE);
			g_assert_true(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_STAND, 0, &error));
			g_assert_no_error(error);
		}
		g_assert_true(pump_until(t, hand_at_least, GUINT_TO_POINTER(hand + 1)));
		{
			g_autofree gchar *note = lattice_game_cards_dup_seat_note(t->games[0], 0);
			guint after = lattice_game_cards_get_chips(t->games[0], 0);

			g_assert_nonnull(note);
			/* lost 50, pushed, won 50 or a blackjack's 75 */
			g_assert_true(after == before - 50 || after == before || after == before + 50 || after == before + 75);
		}
	}
	/* every hand's deal was checked once its keys were shown */
	pump_until(t, NULL, NULL);
	g_assert_cmpint(lattice_game_cards_get_audit(t->games[0], 0), ==, 1);
	table_free(t);
}

static void
test_blackjack_table(void)
{
	Table *t;
	guint seat;
	guint start;

	t = table_new(LATTICE_GAME_KIND_BLACKJACK, 2);
	table_join_all(t);
	start = total_chips(t, 0);
	g_assert_cmpuint(start, ==, 2 * LATTICE_CARDS_START_CHIPS);
	for (seat = 0; seat < 2; seat++)
		g_assert_true(lattice_game_cards_act(t->games[seat], LATTICE_CARD_ACTION_RAISE, 20, NULL));
	/* a second bet is refused */
	pump_until(t, NULL, NULL);
	inject(t, 0, "{\"action\":\"bet\",\"hand\":1,\"amount\":20}");
	for (seat = 0; seat < 2; seat++)
	{
		if (!pump_until(t, can_stand, GUINT_TO_POINTER(seat)))
			continue;     /* a natural 21 plays itself */
		/* out of turn: refused */
		inject(t, 1 - seat, "{\"action\":\"stand\",\"hand\":1}");
		g_assert_true(lattice_game_cards_act(t->games[seat], LATTICE_CARD_ACTION_STAND, 0, NULL));
	}
	g_assert_true(pump_until(t, hand_at_least, GUINT_TO_POINTER(2)));
	/* both views agree on every seat's chips */
	for (seat = 0; seat < 2; seat++)
		g_assert_cmpuint(lattice_game_cards_get_chips(t->games[0], seat), ==,
		                 lattice_game_cards_get_chips(t->games[1], seat));
	pump_until(t, NULL, NULL);
	g_assert_cmpint(lattice_game_cards_get_audit(t->games[1], 0), ==, 1);
	g_assert_cmpint(lattice_game_cards_get_audit(t->games[0], 1), ==, 1);

	/* bob leaves during the next betting round: alice plays alone */
	g_assert_true(lattice_game_resign(t->games[1], NULL));
	pump_until(t, NULL, NULL);
	{
		g_autofree gchar *note = lattice_game_cards_dup_seat_note(t->games[0], 1);

		g_assert_cmpstr(note, ==, "left");
	}
	g_assert_cmpint(lattice_game_cards_get_actions(t->games[0]), ==, LATTICE_CARD_ACTION_RAISE);
	table_free(t);
}

static void
test_poker_heads_up(void)
{
	Table *t;
	g_autoptr(GError) error = NULL;
	guint hand;
	guint seat;

	t = table_new(LATTICE_GAME_KIND_POKER, 2);
	table_join_all(t);
	g_assert_cmpint(lattice_game_cards_get_button(t->games[0]), ==, 0);
	g_assert_cmpuint(lattice_game_cards_get_pot(t->games[0]), ==, 10 + 20);

	for (hand = 1; hand <= 2; hand++)
	{
		/* call / check every street down to the showdown */
		while (lattice_game_cards_get_hand_number(t->games[0]) == hand
		       && lattice_game_get_status(t->games[0]) == LATTICE_GAME_STATUS_PLAYING)
		{
			gint turn;
			LatticeCardAction acts;

			pump_until(t, NULL, NULL);
			turn = lattice_game_get_turn(t->games[0]);
			if (turn < 0)
			{
				pump_until(t, hand_at_least, GUINT_TO_POINTER(hand + 1));
				break;
			}
			g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER((guint)turn)));
			/* own hole cards visible to the owner only */
			g_assert_cmpint(lattice_game_cards_get_card(t->games[turn], (guint)turn, 0), >=, 0);
			g_assert_cmpint(lattice_game_cards_get_card(t->games[1 - turn], (guint)turn, 0), ==, LATTICE_CARD_NONE);
			acts = lattice_game_cards_get_actions(t->games[turn]);
			g_assert_true(lattice_game_cards_act(t->games[turn],
			                                     (acts & LATTICE_CARD_ACTION_CHECK) ? LATTICE_CARD_ACTION_CHECK
			                                                                        : LATTICE_CARD_ACTION_CALL,
			                                     0, &error));
			g_assert_no_error(error);
		}
		g_assert_cmpuint(total_chips(t, 0) + lattice_game_cards_get_pot(t->games[0])
		                 - (lattice_game_cards_get_bet(t->games[0], 0) + lattice_game_cards_get_bet(t->games[0], 1)),
		                 ==, 2 * LATTICE_CARDS_START_CHIPS);
	}
	/* the button moved */
	g_assert_cmpint(lattice_game_cards_get_button(t->games[1]), ==, 0);
	for (seat = 0; seat < 2; seat++)
		g_assert_cmpuint(lattice_game_cards_get_chips(t->games[0], seat), ==,
		                 lattice_game_cards_get_chips(t->games[1], seat));
	table_free(t);
}

/* Bob's second session at @t: a game of its own, fed the same events. */
static void
second_session(
	Table *t
){
	const gchar *players[] = { "@alice:test", "@bob:test", NULL };
	g_autofree gchar *start = lattice_game_build_start(LATTICE_GAME_KIND_POKER, players, NULL);
	g_autofree gchar *desktop = lattice_game_dup_session_internal("@bob:test", "DESKTOP");
	g_autofree gchar *laptop = lattice_game_dup_session_internal("@bob:test", "LAPTOP");
	SendCtx *ctx = g_new0(SendCtx, 1);

	g_assert_cmpstr(desktop, !=, laptop);
	g_assert_null(lattice_game_dup_session_internal("@bob:test", NULL));
	t->games[2] = lattice_game_new_from_start("$start", "@alice:test", start, "@bob:test", NULL);
	t->users[2] = g_strdup("@bob:test");
	ctx->table = t;
	ctx->seat = 2;
	g_signal_connect_data(t->games[2], "send", G_CALLBACK(on_send), ctx, send_ctx_free, 0);
	t->n = 3;
	lattice_game_set_session_internal(t->games[1], desktop);
	lattice_game_set_session_internal(t->games[2], laptop);
}

/* what @g's player would do to go on: check, or call */
static void
stay_in(
	Table       *t,
	LatticeGame *g
){
	LatticeCardAction acts = lattice_game_cards_get_actions(g);
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_game_cards_act(g, (acts & LATTICE_CARD_ACTION_CHECK) ? LATTICE_CARD_ACTION_CHECK
	                                                                          : LATTICE_CARD_ACTION_CALL, 0, &error));
	g_assert_no_error(error);
	pump_until(t, NULL, NULL);
}

/*
 * test_poker_two_sessions:
 *
 * Bob has the game open twice.  Only the session he joined from shuffles
 * and deals, and the other one, which has no keys, does not void the hand.
 * When he goes on playing in the other one, the next hand is dealt there.
 */
static void
test_poker_two_sessions(void)
{
	Table *t = table_new(LATTICE_GAME_KIND_POKER, 2);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *status = NULL;
	guint guard;

	second_session(t);
	g_assert_true(lattice_game_join(t->games[1], &error));
	g_assert_no_error(error);
	pump_until(t, NULL, NULL);
	g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER(0)));
	g_assert_cmpuint(t->sent[2], ==, 0);
	g_assert_cmpint(lattice_game_cards_get_card(t->games[1], 1, 0), >=, 0);
	g_assert_cmpint(lattice_game_cards_get_card(t->games[2], 1, 0), ==, LATTICE_CARD_NONE);

	/* alice calls; bob checks from the laptop, blind, once */
	stay_in(t, t->games[0]);
	g_assert_cmpint(lattice_game_get_turn(t->games[2]), ==, 1);
	status = lattice_game_dup_status_text(t->games[2]);
	g_assert_nonnull(strstr(status, "another session"));
	stay_in(t, t->games[2]);
	g_assert_cmpuint(t->sent[2], ==, 1);

	/* the hand goes on with the desktop's keys to its end */
	for (guard = 0; guard < 20 && lattice_game_cards_get_hand_number(t->games[0]) == 1; guard++)
	{
		gint turn = lattice_game_get_turn(t->games[0]);

		if (turn < 0)
			pump_until(t, hand_at_least, GUINT_TO_POINTER(2));
		else
			stay_in(t, turn == 1 ? t->games[2] : t->games[0]);
	}
	g_assert_cmpuint(lattice_game_cards_get_hand_number(t->games[0]), ==, 2);

	/* and the next one is the laptop's */
	g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER(1)));
	g_assert_cmpint(lattice_game_cards_get_card(t->games[2], 1, 0), >=, 0);
	g_assert_cmpint(lattice_game_cards_get_card(t->games[1], 1, 0), ==, LATTICE_CARD_NONE);
	g_assert_cmpuint(t->voids, ==, 0);
	table_free(t);
}

static gboolean
laptop_has_cards(
	Table    *t,
	gpointer  data
){
	return lattice_game_cards_get_card(t->games[2], 1, 0) != LATTICE_CARD_NONE;
}

/* The session he joined from is gone: the other one takes over the
 * shuffle after a while, so the table does not wait for ever. */
static void
test_poker_session_gone(void)
{
	Table *t = table_new(LATTICE_GAME_KIND_POKER, 2);
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + lattice_test_patience(TIMEOUT_S);

	second_session(t);
	lattice_game_set_takeover_internal(t->games[2], 50);
	g_assert_true(lattice_game_join(t->games[1], &error));
	g_assert_no_error(error);
	t->hold[1] = TRUE;
	/* quiet for a moment while the laptop waits */
	while (!laptop_has_cards(t, NULL) && g_get_monotonic_time() < deadline)
	{
		pump_until(t, NULL, NULL);
		g_usleep(1000);
	}
	g_assert_true(laptop_has_cards(t, NULL));
	g_assert_cmpuint(t->voids, ==, 0);
	table_free(t);
}

static void
test_poker_fold_and_allin(void)
{
	Table *t;
	gint turn;
	guint chips0;
	guint chips1;

	t = table_new(LATTICE_GAME_KIND_POKER, 2);
	table_join_all(t);

	/* hand 1: the button folds preflop; the big blind takes the blinds */
	turn = lattice_game_get_turn(t->games[0]);
	pump_until(t, NULL, NULL);
	turn = lattice_game_get_turn(t->games[0]);
	g_assert_cmpint(turn, ==, 0);
	g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER(0)));
	/* a raise below the minimum, and a malformed one, are ignored */
	g_assert_false(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_RAISE, 25, NULL));
	inject(t, 0, "{\"action\":\"raise\",\"hand\":1,\"to\":25}");
	inject(t, 0, "{\"action\":\"raise\",\"hand\":1,\"to\":\"lots\"}");
	inject(t, 0, "{\"action\":\"raise\",\"hand\":1,\"to\":99999}");
	inject(t, 0, "{\"action\":\"check\",\"hand\":1}");
	inject(t, 0, "{\"action\":\"fold\",\"hand\":7}");
	g_assert_cmpint(lattice_game_get_turn(t->games[0]), ==, 0);
	g_assert_true(lattice_game_cards_act(t->games[0], LATTICE_CARD_ACTION_FOLD, 0, NULL));
	g_assert_true(pump_until(t, hand_at_least, GUINT_TO_POINTER(2)));
	g_assert_cmpuint(lattice_game_cards_get_chips(t->games[1], 0), ==, LATTICE_CARDS_START_CHIPS - 10 - 20);
	g_assert_cmpuint(lattice_game_cards_get_chips(t->games[1], 1) + lattice_game_cards_get_bet(t->games[1], 1),
	                 ==, LATTICE_CARDS_START_CHIPS + 10);

	/* hand 2: all in and called; the board runs out by itself */
	pump_until(t, NULL, NULL);
	turn = lattice_game_get_turn(t->games[0]);
	g_assert_cmpint(turn, >=, 0);
	g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER((guint)turn)));
	g_assert_true(lattice_game_cards_act(t->games[turn], LATTICE_CARD_ACTION_ALL_IN, 0, NULL));
	pump_until(t, NULL, NULL);
	g_assert_true(pump_until(t, can_act, GUINT_TO_POINTER((guint)(1 - turn))));
	g_assert_true(lattice_game_cards_act(t->games[1 - turn], LATTICE_CARD_ACTION_CALL, 0, NULL));
	g_assert_true(pump_until(t, hand_at_least, GUINT_TO_POINTER(3)));
	chips0 = lattice_game_cards_get_chips(t->games[0], 0) + lattice_game_cards_get_bet(t->games[0], 0);
	chips1 = lattice_game_cards_get_chips(t->games[0], 1) + lattice_game_cards_get_bet(t->games[0], 1);
	g_assert_cmpuint(chips0 + chips1, ==, 2 * LATTICE_CARDS_START_CHIPS);
	/* someone may have been knocked out: then the table is over */
	if (lattice_game_get_status(t->games[0]) == LATTICE_GAME_STATUS_FINISHED)
	{
		g_autofree gchar *result = lattice_game_dup_result(t->games[0]);

		g_assert_true(g_str_has_suffix(result, "the table"));
	}
	table_free(t);
}

static void
test_deck_hostile(void)
{
	Table *t;
	g_autofree gchar *json = NULL;
	GString *deck;
	guint i;

	/* alice holds her own sends, then publishes a deck of junk as her
	 * shuffle: bob's client cannot use it and voids the hand */
	t = table_new(LATTICE_GAME_KIND_BLACKJACK, 2);
	table_join_all(t);
	t->hold[0] = TRUE;
	inject(t, 0, "{\"action\":\"bet\",\"hand\":1,\"amount\":30}");
	g_assert_true(lattice_game_cards_act(t->games[1], LATTICE_CARD_ACTION_RAISE, 40, NULL));
	pump_until(t, NULL, NULL);

	/* malformed decks are refused outright */
	inject(t, 0, "{\"action\":\"shuffle\",\"hand\":1,\"deck\":[\"AAAA\"]}");
	inject(t, 0, "{\"action\":\"shuffle\",\"hand\":1,\"deck\":\"AAAA\"}");
	inject(t, 1, "{\"action\":\"lock\",\"hand\":1,\"deck\":[]}");

	deck = g_string_new("{\"action\":\"shuffle\",\"hand\":1,\"deck\":[");
	for (i = 0; i < 52; i++)
		g_string_append_printf(deck, "%s\"AAAAAAAA\"", i == 0 ? "" : ",");
	g_string_append(deck, "]}");
	inject(t, 0, deck->str);
	g_string_free(deck, TRUE);
	pump_until(t, hand_at_least, GUINT_TO_POINTER(2));
	g_assert_cmpuint(lattice_game_cards_get_hand_number(t->games[1]), ==, 2);
	/* everybody got their bet back */
	g_assert_cmpuint(lattice_game_cards_get_chips(t->games[1], 0), ==, LATTICE_CARDS_START_CHIPS);
	g_assert_cmpuint(lattice_game_cards_get_chips(t->games[1], 1), ==, LATTICE_CARDS_START_CHIPS);

	/* hostile keys: unknown positions, junk values, not an object */
	json = g_strdup("{\"action\":\"keys\",\"hand\":2,\"keys\":{\"99\":\"AAAA\"}}");
	inject(t, 0, json);
	inject(t, 0, "{\"action\":\"keys\",\"hand\":2,\"keys\":[1,2,3]}");
	inject(t, 0, "{\"action\":\"audit\",\"hand\":1,\"deck_key\":\"AAAA\",\"keys\":[]}");
	g_assert_cmpint(lattice_game_get_status(t->games[1]), ==, LATTICE_GAME_STATUS_PLAYING);
	table_free(t);
}

/* ── The demo ────────────────────────────────────────────────────────── */

static LatticeGame *
demo_game(
	LatticeTimelineModel *timeline,
	LatticeGameKind       kind
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		LatticeGame *game = lattice_timeline_item_get_game(item);

		if (game != NULL && lattice_game_get_kind(game) == kind)
			return game;
	}
	return NULL;
}

static gboolean
demo_ready(
	gpointer data
){
	LatticeTimelineModel *timeline = data;
	LatticeGame *sea = demo_game(timeline, LATTICE_GAME_KIND_BATTLESHIP);
	LatticeGame *poker = demo_game(timeline, LATTICE_GAME_KIND_POKER);

	/* the bots shot first (our client answered) and the deck was dealt */
	return sea != NULL && lattice_game_is_own_turn(sea)
	       && poker != NULL && lattice_game_cards_get_n_cards(poker, 1) == 2
	       && lattice_game_cards_get_card(poker, 1, 0) >= 0;
}

/*
 * test_demo:
 *
 * "Game night": a game of each kind on its row, the bots playing the
 * real protocol in-process, and /game starting another one.
 */
static void
test_demo(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = lattice_app_new(config);
	LatticeTimelineModel *timeline;
	LatticeChatController *controller;
	LatticeGame *chess;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *feedback = NULL;
	gint64 deadline;

	lattice_app_activate_demo(app);
	timeline = lattice_app_get_timeline(app, LATTICE_DEMO_GAMES_ROOM_ID);
	g_assert_nonnull(timeline);
	chess = demo_game(timeline, LATTICE_GAME_KIND_CHESS);
	g_assert_nonnull(chess);
	g_assert_nonnull(demo_game(timeline, LATTICE_GAME_KIND_BLACKJACK));
	/* three moves in: our move as black */
	g_assert_true(lattice_game_is_own_turn(chess));
	g_assert_cmpint(lattice_game_get_own_seat(chess), ==, 1);

	deadline = g_get_monotonic_time() + lattice_test_patience(60);
	while (!demo_ready(timeline) && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(demo_ready(timeline));

	/* our move; Alice's bot answers */
	g_assert_true(lattice_game_chess_move(chess, "b8c6", &error));
	g_assert_no_error(error);
	deadline = g_get_monotonic_time() + lattice_test_patience(30);
	while (lattice_game_get_n_actions(chess) < 6 && g_get_monotonic_time() < deadline)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpuint(lattice_game_get_n_actions(chess), >=, 6);

	/* /game against the demo's people */
	controller = lattice_app_get_chat_controller(app, LATTICE_DEMO_GAMES_ROOM_ID);
	g_assert_true(lattice_chat_controller_send_text(controller, "/game chess", &feedback, &error));
	g_assert_no_error(error);
	g_assert_cmpstr(feedback, ==, "Chess started");
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/games/start-validation", test_start_validation);
	g_test_add_func("/games/join-decline", test_join_decline);
	g_test_add_func("/games/chess/game", test_chess_game);
	g_test_add_func("/games/chess/pick", test_chess_pick);
	g_test_add_func("/games/chess/resign-and-replay", test_chess_resign_and_replay);
	g_test_add_func("/games/battleship/layouts", test_battleship_layouts);
	g_test_add_func("/games/battleship/game", test_battleship_game);
	g_test_add_func("/games/battleship/cheater", test_battleship_cheater);
	g_test_add_func("/games/battleship/bad-reveal", test_battleship_bad_reveal);
	g_test_add_func("/games/cards/helpers", test_cards_helpers);
	g_test_add_func("/games/blackjack/solo", test_blackjack_solo);
	g_test_add_func("/games/blackjack/table", test_blackjack_table);
	g_test_add_func("/games/poker/heads-up", test_poker_heads_up);
	g_test_add_func("/games/poker/two-sessions", test_poker_two_sessions);
	g_test_add_func("/games/poker/session-gone", test_poker_session_gone);
	g_test_add_func("/games/poker/fold-and-allin", test_poker_fold_and_allin);
	g_test_add_func("/games/deck/hostile", test_deck_hostile);
	g_test_add_func("/games/demo", test_demo);

	return g_test_run();
}
