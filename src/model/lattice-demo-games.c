/* lattice-demo-games.c - the offline demo's games
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Part of LatticeDemoSource (`lattice --demo`): a "Game night" room with
 * a game of each kind under way against the demo's people, who are bots
 * here.  Every seat is a real LatticeGame (the bots' too, each believing
 * it is its player), and this file plays the server: whatever any seat
 * sends gets an event id and a timestamp and is fed to every seat in the
 * same order, exactly as a homeserver's timeline would.  So the demo runs
 * the real protocol, mental-poker deck and Battleship commitments
 * included, and nothing leaves the process.
 *
 * The bots are simple: a random legal chess move, a random shot, a
 * blackjack hand hit below 17, and a hold'em player who checks, calls
 * small bets and folds the rest.  /game in a demo room starts a new game
 * against them.
 */

#include "lattice.h"
#include "model/lattice-demo-games-private.h"

#include <string.h>

#define DEMO_GAMES_ROOM_KEY  "lattice-demo-games"
#define BOT_DELAY_MS         (450)

typedef struct
{
	gchar *sender;
	gchar *json;
} Queued;

typedef struct _DemoGame DemoGame;

struct _LatticeDemoGames
{
	gchar      *own;
	GHashTable *games;     /* start event id -> DemoGame */
	guint       next;
	gint64      ts;        /* the pretend server's clock (ms) */
};

struct _DemoGame
{
	LatticeDemoGames *owner;
	gchar            *start_id;
	LatticeGame      *seats[LATTICE_GAME_MAX_PLAYERS];
	gchar            *players[LATTICE_GAME_MAX_PLAYERS];
	guint             n;
	gint              own;
	GQueue           *queue;
	guint             deliver_id;
	guint             bot_id;
	guint             actions;
};

static const struct
{
	const gchar *id;
	const gchar *name;
} demo_names[] = {
	{ "@you:lattice.demo", "You" },
	{ "@alice:lattice.demo", "Alice Chen" },
	{ "@bob:matrix.org", "Bob Martin" },
	{ "@carol:lattice.demo", "Carol Diaz" },
};

static const gchar *
display_name(
	const gchar *user_id
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(demo_names); i++)
		if (g_strcmp0(demo_names[i].id, user_id) == 0)
			return demo_names[i].name;
	return user_id;
}

static void
queued_free(
	gpointer data
){
	Queued *q;

	q = data;
	g_free(q->sender);
	g_free(q->json);
	g_free(q);
}

static void on_seat_send(LatticeGame *game, const gchar *json, gpointer user_data);
static void on_seat_changed(LatticeGame *game, gpointer user_data);

static void
demo_game_free(
	gpointer data
){
	DemoGame *dg;
	guint i;

	dg = data;
	g_clear_handle_id(&dg->deliver_id, g_source_remove);
	g_clear_handle_id(&dg->bot_id, g_source_remove);
	for (i = 0; i < dg->n; i++)
	{
		/* a seat may outlive us (the timeline holds the own one, a worker
		 * thread any of them): nothing of ours may run from it again */
		g_signal_handlers_disconnect_matched(dg->seats[i], G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
		                                     (gpointer)on_seat_send, NULL);
		g_signal_handlers_disconnect_matched(dg->seats[i], G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
		                                     (gpointer)on_seat_changed, NULL);
		g_object_unref(dg->seats[i]);
		g_free(dg->players[i]);
	}
	g_queue_free_full(dg->queue, queued_free);
	g_free(dg->start_id);
	g_free(dg);
}

LatticeDemoGames *
lattice_demo_games_new(
	const gchar *own_user_id
){
	LatticeDemoGames *self;

	self = g_new0(LatticeDemoGames, 1);
	self->own = g_strdup(own_user_id);
	self->games = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, demo_game_free);
	self->ts = g_get_real_time() / 1000;
	return self;
}

void
lattice_demo_games_free(
	LatticeDemoGames *self
){
	if (self == NULL)
		return;
	g_hash_table_unref(self->games);
	g_free(self->own);
	g_free(self);
}

/* ── The pretend server ──────────────────────────────────────────────── */

/* Feeds everything queued to every seat, in order. */
static void
flush(
	DemoGame *dg
){
	Queued *q;

	while ((q = g_queue_pop_head(dg->queue)) != NULL)
	{
		g_autofree gchar *id = g_strdup_printf("%s-a%u", dg->start_id, ++dg->actions);
		guint i;

		dg->owner->ts++;
		for (i = 0; i < dg->n; i++)
			lattice_game_feed(dg->seats[i], id, q->sender, q->json, dg->owner->ts, NULL);
		queued_free(q);
	}
}

static gboolean bot_tick(gpointer user_data);

static void
schedule_bots(
	DemoGame *dg
){
	if (dg->bot_id == 0)
		dg->bot_id = g_timeout_add(BOT_DELAY_MS, bot_tick, dg);
}

static gboolean
deliver_cb(
	gpointer user_data
){
	DemoGame *dg;

	dg = user_data;
	dg->deliver_id = 0;
	flush(dg);
	schedule_bots(dg);
	return G_SOURCE_REMOVE;
}

typedef struct
{
	DemoGame *dg;
	guint     seat;
} SeatRef;

static void
on_seat_send(
	LatticeGame *game,
	const gchar *json,
	gpointer     user_data
){
	SeatRef *ref;
	Queued *q;

	ref = user_data;
	q = g_new0(Queued, 1);
	q->sender = g_strdup(ref->dg->players[ref->seat]);
	q->json = g_strdup(json);
	g_queue_push_tail(ref->dg->queue, q);
	/* like a server: the echo comes back a moment later */
	if (ref->dg->deliver_id == 0)
		ref->dg->deliver_id = g_timeout_add(LATTICE_DEMO_ACK_DELAY_MS / 3, deliver_cb, ref->dg);
}

static void
on_seat_changed(
	LatticeGame *game,
	gpointer     user_data
){
	schedule_bots(user_data);
}

static void
seat_ref_free(
	gpointer  data,
	GClosure *closure
){
	g_free(data);
}

/* ── Bots ────────────────────────────────────────────────────────────── */

static void
bot_chess(
	LatticeGame *g
){
	g_auto(GStrv) moves = NULL;
	guint n;

	moves = lattice_chess_position_list_moves(lattice_game_chess_get_position(g));
	n = g_strv_length(moves);
	if (n > 0)
		lattice_game_chess_move(g, moves[g_random_int_range(0, (gint32)n)], NULL);
}

static void
bot_battleship(
	LatticeGame *g,
	guint        seat
){
	guint tries;

	if (lattice_game_battleship_needs_layout(g))
	{
		g_autofree gchar *layout = lattice_battleship_layout_random(NULL);

		if (layout != NULL)
			lattice_game_battleship_place(g, layout, NULL);
		return;
	}
	if (!lattice_game_is_own_turn(g) || lattice_game_get_busy(g))
		return;
	for (tries = 0; tries < 500; tries++)
	{
		guint cell = (guint)g_random_int_range(0, LATTICE_BATTLESHIP_SIZE * LATTICE_BATTLESHIP_SIZE);

		if (lattice_game_battleship_get_cell(g, 1 - seat, cell) == LATTICE_BATTLESHIP_CELL_EMPTY)
		{
			lattice_game_battleship_fire(g, cell, NULL);
			return;
		}
	}
}

static void
bot_cards(
	LatticeGame *g,
	guint        seat
){
	LatticeCardAction acts;

	acts = lattice_game_cards_get_actions(g);
	if (acts == LATTICE_CARD_ACTION_NONE || lattice_game_is_computing(g))
		return;
	if (lattice_game_get_kind(g) == LATTICE_GAME_KIND_BLACKJACK)
	{
		gint cards[12];
		guint n;
		guint i;

		if (acts & LATTICE_CARD_ACTION_RAISE)
		{
			lattice_game_cards_act(g, LATTICE_CARD_ACTION_RAISE, 20, NULL);
			return;
		}
		n = MIN(lattice_game_cards_get_n_cards(g, seat), 12u);
		for (i = 0; i < n; i++)
			cards[i] = lattice_game_cards_get_card(g, seat, i);
		lattice_game_cards_act(g, lattice_blackjack_hand_value(cards, n, NULL) < 17
		                       ? LATTICE_CARD_ACTION_HIT : LATTICE_CARD_ACTION_STAND, 0, NULL);
		return;
	}
	if (acts & LATTICE_CARD_ACTION_CHECK)
		lattice_game_cards_act(g, LATTICE_CARD_ACTION_CHECK, 0, NULL);
	else if ((acts & LATTICE_CARD_ACTION_CALL)
	         && lattice_game_cards_get_to_call(g) <= lattice_game_cards_get_chips(g, seat) / 4)
		lattice_game_cards_act(g, LATTICE_CARD_ACTION_CALL, 0, NULL);
	else
		lattice_game_cards_act(g, LATTICE_CARD_ACTION_FOLD, 0, NULL);
}

/* Every bot gets one go: join, move, fire, bet or play. */
static gboolean
bot_tick(
	gpointer user_data
){
	DemoGame *dg;
	guint i;

	dg = user_data;
	dg->bot_id = 0;
	for (i = 0; i < dg->n; i++)
	{
		LatticeGame *g;

		if ((gint)i == dg->own)
			continue;
		g = dg->seats[i];
		if (lattice_game_get_status(g) == LATTICE_GAME_STATUS_WAITING)
		{
			if (!lattice_game_get_joined(g, i))
				lattice_game_join(g, NULL);
			continue;
		}
		if (lattice_game_get_status(g) != LATTICE_GAME_STATUS_PLAYING)
			continue;
		switch (lattice_game_get_kind(g))
		{
		case LATTICE_GAME_KIND_CHESS:
			if (lattice_game_is_own_turn(g))
				bot_chess(g);
			break;
		case LATTICE_GAME_KIND_BATTLESHIP:
			bot_battleship(g, i);
			break;
		case LATTICE_GAME_KIND_BLACKJACK:
		case LATTICE_GAME_KIND_POKER:
		default:
			bot_cards(g, i);
			break;
		}
	}
	return G_SOURCE_REMOVE;
}

/* ── Games ───────────────────────────────────────────────────────────── */

/*
 * new_game:
 *
 * A game in @timeline: the start row, one LatticeGame per seat, the own
 * one on the row.  @players[0] starts it.
 */
static DemoGame *
new_game(
	LatticeDemoGames     *self,
	LatticeTimelineModel *timeline,
	LatticeGameKind       kind,
	const gchar * const  *players
){
	DemoGame *dg;
	LatticeEventData *data;
	g_autofree gchar *start = NULL;
	GString *title;
	guint i;

	start = lattice_game_build_start(kind, players, NULL);
	if (start == NULL)
		return NULL;
	dg = g_new0(DemoGame, 1);
	dg->owner = self;
	dg->start_id = g_strdup_printf("$demo-game-%u", ++self->next);
	dg->queue = g_queue_new();
	dg->own = -1;
	dg->n = g_strv_length((gchar **)players);
	for (i = 0; i < dg->n; i++)
	{
		SeatRef *ref;

		dg->players[i] = g_strdup(players[i]);
		dg->seats[i] = lattice_game_new_from_start(dg->start_id, players[0], start, players[i], NULL);
		if (g_strcmp0(players[i], self->own) == 0)
			dg->own = (gint)i;
		ref = g_new0(SeatRef, 1);
		ref->dg = dg;
		ref->seat = i;
		g_signal_connect_data(dg->seats[i], "send", G_CALLBACK(on_seat_send), ref, seat_ref_free, 0);
		g_signal_connect(dg->seats[i], "changed", G_CALLBACK(on_seat_changed), dg);
	}
	g_hash_table_insert(self->games, g_strdup(dg->start_id), dg);
	{
		guint k;

		for (i = 0; i < dg->n; i++)
			for (k = 0; k < dg->n; k++)
				lattice_game_set_player_name(dg->seats[i], k, display_name(players[k]));
	}

	/* the start row, titled like lattice_convert_game_title() does */
	title = g_string_new(lattice_game_kind_get_title(kind));
	for (i = 0; i < dg->n; i++)
		g_string_append_printf(title, "%s%s", i == 0 ? ": " : (dg->n == 2 ? " vs " : ", "), display_name(players[i]));
	self->ts++;
	data = lattice_event_data_new(dg->start_id, players[0], self->ts, LATTICE_TIMELINE_ITEM_KIND_GAME);
	lattice_event_data_set_sender_profile(data, display_name(players[0]), NULL);
	lattice_event_data_set_body(data, title->str, NULL);
	g_string_free(title, TRUE);
	lattice_timeline_model_append_event(timeline, data);
	lattice_event_data_free(data);
	if (dg->own >= 0)
		lattice_timeline_model_set_game(timeline, dg->seats[dg->own]);
	schedule_bots(dg);
	return dg;
}

/* The seat of @user_id in @dg acts now and the server answers at once. */
static LatticeGame *
seat_of(
	DemoGame    *dg,
	const gchar *user_id
){
	guint i;

	for (i = 0; i < dg->n; i++)
		if (g_strcmp0(dg->players[i], user_id) == 0)
			return dg->seats[i];
	return NULL;
}

void
lattice_demo_games_fill_showcase(
	LatticeDemoGames     *self,
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	gint64                now_ms
){
	static const gchar * const chess_players[] = { "@alice:lattice.demo", "@you:lattice.demo", NULL };
	static const gchar * const sea_players[] = { "@bob:matrix.org", "@you:lattice.demo", NULL };
	static const gchar * const bj_players[] = { "@you:lattice.demo", "@bob:matrix.org", NULL };
	static const gchar * const poker_players[] = {
		"@carol:lattice.demo", "@you:lattice.demo", "@alice:lattice.demo", NULL
	};
	static const gchar * const opening[] = { "e2e4", "e7e5", "g1f3", NULL };
	DemoGame *dg;
	guint i;

	self->ts = now_ms - 60 * 60 * 1000;

	/* chess with Alice, three moves in: our move */
	dg = new_game(self, timeline, LATTICE_GAME_KIND_CHESS, chess_players);
	if (dg != NULL)
	{
		lattice_game_join(seat_of(dg, self->own), NULL);
		flush(dg);
		for (i = 0; opening[i] != NULL; i++)
		{
			lattice_game_chess_move(dg->seats[i % 2], opening[i], NULL);
			flush(dg);
		}
	}

	/* Battleship with Bob: both fleets placed, Bob shoots first */
	dg = new_game(self, timeline, LATTICE_GAME_KIND_BATTLESHIP, sea_players);
	if (dg != NULL)
	{
		g_autofree gchar *layout = lattice_battleship_layout_random(NULL);

		lattice_game_join(seat_of(dg, self->own), NULL);
		flush(dg);
		lattice_game_battleship_place(seat_of(dg, self->own), layout, NULL);
		flush(dg);
	}

	/* blackjack with Bob and hold'em with Carol and Alice: the bots
	 * join and bet; the deck is shuffled once the main loop runs */
	dg = new_game(self, timeline, LATTICE_GAME_KIND_BLACKJACK, bj_players);
	dg = new_game(self, timeline, LATTICE_GAME_KIND_POKER, poker_players);
	if (dg != NULL)
	{
		lattice_game_join(seat_of(dg, self->own), NULL);
		flush(dg);
	}
	(void)room_id;
}

/* ::game in a demo room: a new game against the demo's people. */
static gboolean
on_game(
	LatticeChatController *controller,
	LatticeGameKind        kind,
	GStrv                  invitees,
	gpointer               user_data
){
	LatticeDemoGames *self;
	g_autoptr(GPtrArray) players = NULL;
	guint i;

	self = g_object_get_data(G_OBJECT(user_data), DEMO_GAMES_ROOM_KEY);
	if (self == NULL)
		return FALSE;
	players = g_ptr_array_new();
	g_ptr_array_add(players, self->own);
	for (i = 0; invitees != NULL && invitees[i] != NULL; i++)
		g_ptr_array_add(players, invitees[i]);
	/* nobody named: the demo's people make up the table */
	if (players->len < lattice_game_kind_get_min_players(kind))
		g_ptr_array_add(players, (gpointer)"@alice:lattice.demo");
	if (kind == LATTICE_GAME_KIND_POKER && players->len < 3 && invitees != NULL && invitees[0] == NULL)
		g_ptr_array_add(players, (gpointer)"@bob:matrix.org");
	g_ptr_array_add(players, NULL);
	return new_game(self, lattice_chat_controller_get_timeline(controller), kind,
	                (const gchar * const *)players->pdata) != NULL;
}

void
lattice_demo_games_attach(
	LatticeDemoGames      *self,
	GObject               *owner,
	LatticeChatController *controller
){
	g_object_set_data(owner, DEMO_GAMES_ROOM_KEY, self);
	g_signal_connect_object(controller, "game", G_CALLBACK(on_game), owner, 0);
}
