/* lattice-game-battleship.c - the Battleship engine of LatticeGame
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two players, a 10x10 board each, a fleet of five ships (5, 4, 3, 3
 * and 2 cells).  Nobody shows their board until the end, so each player
 * first commits to it (matrix_game_commit(): a salted hash) and opens
 * the commitment when the game is over; every client then checks the
 * board against every answer that player gave.
 *
 * Actions:
 *   commit  {"commitment": b64}          once per player, before play
 *   fire    {"cell": 0..99}              the player to move; one shot in
 *                                        flight at a time
 *   answer  {"cell", "result": "miss" | "hit" | "sunk",
 *            "ship": 0..4, "cells": [...]}  the player shot at, for the
 *                                        shot in flight (sent by the
 *                                        client itself: a duty)
 *   reveal  {"layout": "...", "nonce": b64}  after the end (a duty)
 *   resign  {}
 * Turns alternate after every answer; the inviter shoots first.  The
 * fifth sunk ship ends the game.
 *
 * A layout is "cell,dir" per ship in fleet order, joined by ";", with
 * cell the bow (top or left end) and dir "h" (to the right) or "v"
 * (downward): "0,h;20,h;40,v;45,h;90,h".  Ships may touch, not overlap.
 *
 * The board and its nonce are this client's secret and live only in
 * memory: a client restarted mid-game cannot answer and says so.
 */

#include "lattice.h"
#include "game/lattice-game-private.h"
#include "matrix-glib.h"

#include <string.h>

#define N_CELLS     (LATTICE_BATTLESHIP_SIZE * LATTICE_BATTLESHIP_SIZE)
#define FLEET_CELLS (5 + 4 + 3 + 3 + 2)
#define MAX_LAYOUT  (64)

static const guint fleet[LATTICE_BATTLESHIP_N_SHIPS] = { 5, 4, 3, 3, 2 };
static const gchar * const fleet_names[LATTICE_BATTLESHIP_N_SHIPS] = {
	"carrier", "battleship", "cruiser", "submarine", "destroyer"
};

typedef enum
{
	PHASE_PLACING,
	PHASE_FIRING
} Phase;

/* what one board shows: indexed by LatticeBattleshipCell */
typedef struct
{
	Phase    phase;
	gchar   *commitment[2];
	guint8   cells[2][N_CELLS];   /* shots at seat's board (LatticeBattleshipCell) */
	gint8    answered_ship[2][N_CELLS]; /* ship a "sunk" answer named for a cell, or -1 */
	gboolean sunk[2][LATTICE_BATTLESHIP_N_SHIPS];
	guint    ships_left[2];
	guint    shooter;
	gint     pending;             /* cell of the shot in flight, or -1 */
	gint     winner;              /* -1 while playing */
	gchar   *outcome;             /* the result before any board check */
	gint     verdict[2];          /* 0 not revealed, 1 honest, -1 caught */
} BsState;

typedef struct
{
	gchar  *layout;
	gchar  *nonce;
	gchar  *commitment;
	guint8  ship_of[N_CELLS];     /* ship index + 1, or 0 for water */
} BsSecrets;

/* ── Layouts ─────────────────────────────────────────────────────────── */

/*
 * parse_layout:
 *
 * Reads @layout into @ship_of (ship index + 1 per cell, 0 for water).
 * Exactly five ships in fleet order, on the board, not overlapping.
 */
static gboolean
parse_layout(
	const gchar *layout,
	guint8       ship_of[N_CELLS]
){
	g_auto(GStrv) parts = NULL;
	guint i;

	memset(ship_of, 0, N_CELLS);
	if (layout == NULL || strnlen(layout, MAX_LAYOUT + 1) > MAX_LAYOUT)
		return FALSE;
	parts = g_strsplit(layout, ";", -1);
	if (g_strv_length(parts) != LATTICE_BATTLESHIP_N_SHIPS)
		return FALSE;
	for (i = 0; i < LATTICE_BATTLESHIP_N_SHIPS; i++)
	{
		g_auto(GStrv) fields = NULL;
		guint64 bow;
		guint row;
		guint col;
		guint k;
		gboolean horizontal;

		fields = g_strsplit(parts[i], ",", -1);
		if (g_strv_length(fields) != 2
		    || !g_ascii_string_to_unsigned(fields[0], 10, 0, N_CELLS - 1, &bow, NULL))
			return FALSE;
		if (g_strcmp0(fields[1], "h") == 0)
			horizontal = TRUE;
		else if (g_strcmp0(fields[1], "v") == 0)
			horizontal = FALSE;
		else
			return FALSE;
		row = (guint)bow / LATTICE_BATTLESHIP_SIZE;
		col = (guint)bow % LATTICE_BATTLESHIP_SIZE;
		if ((horizontal ? col : row) + fleet[i] > LATTICE_BATTLESHIP_SIZE)
			return FALSE;
		for (k = 0; k < fleet[i]; k++)
		{
			guint cell;

			cell = horizontal ? (guint)bow + k : (guint)bow + k * LATTICE_BATTLESHIP_SIZE;
			if (ship_of[cell] != 0)
				return FALSE;
			ship_of[cell] = (guint8)(i + 1);
		}
	}
	return TRUE;
}

/**
 * lattice_battleship_ship_length:
 * @ship: 0 (carrier) to 4 (destroyer)
 *
 * Returns: the ship's length in cells, 0 for no such ship
 */
guint
lattice_battleship_ship_length(
	guint ship
){
	return ship < LATTICE_BATTLESHIP_N_SHIPS ? fleet[ship] : 0;
}

/**
 * lattice_battleship_layout_is_valid:
 * @layout: (nullable): a fleet layout ("0,h;20,h;40,v;45,h;90,h")
 * @error: return location for a #GError, or %NULL
 *
 * Whether @layout places the five ships in fleet order (lengths 5, 4,
 * 3, 3, 2) on the board without overlap.  Each ship is "bow,dir": the
 * top or left cell and "h" or "v".
 *
 * Returns: %TRUE for a valid layout
 */
gboolean
lattice_battleship_layout_is_valid(
	const gchar *layout,
	GError     **error
){
	guint8 ship_of[N_CELLS];

	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (!parse_layout(layout, ship_of))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid fleet layout");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_battleship_layout_random:
 * @error: return location for a #GError, or %NULL
 *
 * A random valid layout, drawn from the CSPRNG (the layout is a secret).
 *
 * Returns: (transfer full) (nullable): the layout
 */
gchar *
lattice_battleship_layout_random(
	GError **error
){
	guint8 ship_of[N_CELLS];
	GString *out;
	guint i;

	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	memset(ship_of, 0, sizeof(ship_of));
	out = g_string_new(NULL);
	for (i = 0; i < LATTICE_BATTLESHIP_N_SHIPS; i++)
	{
		guint attempts;

		/* draw positions until one fits; the board is never so full
		 * that this takes long */
		for (attempts = 0; attempts < 10000; attempts++)
		{
			guint8 r[2];
			guint bow;
			guint k;
			gboolean horizontal;
			gboolean fits;

			if (!matrix_secure_random(r, sizeof(r), error))
			{
				g_string_free(out, TRUE);
				return NULL;
			}
			if (r[0] >= 200)
				continue;
			bow = r[0] % N_CELLS;
			horizontal = (r[1] & 1) == 0;
			if ((horizontal ? bow % LATTICE_BATTLESHIP_SIZE : bow / LATTICE_BATTLESHIP_SIZE) + fleet[i]
			    > LATTICE_BATTLESHIP_SIZE)
				continue;
			fits = TRUE;
			for (k = 0; k < fleet[i] && fits; k++)
				fits = ship_of[horizontal ? bow + k : bow + k * LATTICE_BATTLESHIP_SIZE] == 0;
			if (!fits)
				continue;
			for (k = 0; k < fleet[i]; k++)
				ship_of[horizontal ? bow + k : bow + k * LATTICE_BATTLESHIP_SIZE] = (guint8)(i + 1);
			g_string_append_printf(out, "%s%u,%s", i == 0 ? "" : ";", bow, horizontal ? "h" : "v");
			break;
		}
	}
	return g_string_free(out, FALSE);
}

/**
 * lattice_battleship_layout_ship_at:
 * @layout: (nullable): a fleet layout
 * @cell: 0 to 99
 *
 * Which ship of @layout covers @cell, for drawing a fleet before it is
 * placed.
 *
 * Returns: the ship (0 carrier .. 4 destroyer), or -1 for water or an
 *   invalid layout
 */
gint
lattice_battleship_layout_ship_at(
	const gchar *layout,
	guint        cell
){
	guint8 ship_of[N_CELLS];

	if (cell >= N_CELLS || !parse_layout(layout, ship_of))
		return -1;
	return (gint)ship_of[cell] - 1;
}

/**
 * lattice_battleship_cell_name:
 * @cell: 0 to 99
 *
 * Returns: (transfer full): the cell as a column letter and row number
 *   ("A1" top left, "J10" bottom right)
 */
gchar *
lattice_battleship_cell_name(
	guint cell
){
	if (cell >= N_CELLS)
		return g_strdup("??");
	return g_strdup_printf("%c%u", 'A' + (gint)(cell % LATTICE_BATTLESHIP_SIZE),
	                       cell / LATTICE_BATTLESHIP_SIZE + 1);
}

/* ── State ───────────────────────────────────────────────────────────── */

static void
bs_secrets_free(
	gpointer data
){
	BsSecrets *s;

	s = data;
	if (s->layout != NULL)
	{
		matrix_secure_wipe(s->layout, strlen(s->layout));
		g_free(s->layout);
	}
	if (s->nonce != NULL)
		matrix_secure_free_string(s->nonce);
	g_free(s->commitment);
	matrix_secure_wipe(s->ship_of, sizeof(s->ship_of));
	g_free(s);
}

static gpointer
bs_state_new(
	LatticeGame *game
){
	BsState *s;

	s = g_new0(BsState, 1);
	s->phase = PHASE_PLACING;
	s->pending = -1;
	s->winner = -1;
	s->ships_left[0] = LATTICE_BATTLESHIP_N_SHIPS;
	s->ships_left[1] = LATTICE_BATTLESHIP_N_SHIPS;
	memset(s->answered_ship, -1, sizeof(s->answered_ship));
	return s;
}

static void
bs_state_free(
	gpointer state
){
	BsState *s;

	s = state;
	g_free(s->commitment[0]);
	g_free(s->commitment[1]);
	g_free(s->outcome);
	g_free(s);
}

static void
bs_begin(
	LatticeGame *game,
	gpointer     state
){
}

/* This client's secrets, when they belong to the commitment on record. */
static BsSecrets *
own_secrets(
	LatticeGame *game,
	BsState     *s
){
	BsSecrets *sec;
	gint own;

	own = lattice_game_get_own_seat(game);
	sec = lattice_game_get_secrets_internal(game);
	if (own < 0 || sec == NULL)
		return NULL;
	if (s->commitment[own] != NULL && g_strcmp0(s->commitment[own], sec->commitment) != 0)
		return NULL;
	return sec;
}

/* The result line: the outcome, then what the board checks found. */
static void
publish_result(
	LatticeGame *game,
	BsState     *s
){
	GString *text;
	guint seat;

	text = g_string_new(s->outcome);
	for (seat = 0; seat < 2; seat++)
	{
		g_autofree gchar *who = lattice_game_seat_name_internal(game, seat);

		if (s->verdict[seat] < 0)
		{
			if ((gint)seat == lattice_game_get_own_seat(game))
				g_string_append(text, "; your board did not match your answers");
			else
				g_string_append_printf(text, "; %s's board did not match their answers", who);
		}
	}
	if (s->verdict[0] > 0 && s->verdict[1] > 0)
		g_string_append(text, " (both boards checked)");
	lattice_game_finish_internal(game, LATTICE_GAME_STATUS_FINISHED, text->str);
	g_string_free(text, TRUE);
}

/*
 * check_board:
 *
 * The revealed @ship_of against every answer @seat gave: water where
 * they said miss, a ship where they said hit, and each sunk ship's
 * cells exactly the ship's.
 */
static gboolean
check_board(
	BsState      *s,
	guint         seat,
	const guint8  ship_of[N_CELLS]
){
	guint cell;

	for (cell = 0; cell < N_CELLS; cell++)
	{
		switch (s->cells[seat][cell])
		{
		case LATTICE_BATTLESHIP_CELL_MISS:
			if (ship_of[cell] != 0)
				return FALSE;
			break;
		case LATTICE_BATTLESHIP_CELL_HIT:
			if (ship_of[cell] == 0)
				return FALSE;
			break;
		case LATTICE_BATTLESHIP_CELL_SUNK:
			if (ship_of[cell] == 0 || (gint)ship_of[cell] - 1 != s->answered_ship[seat][cell])
				return FALSE;
			break;
		default:
			break;
		}
	}
	/* a ship reported sunk must have all of its cells shot */
	for (cell = 0; cell < N_CELLS; cell++)
		if (ship_of[cell] != 0 && s->sunk[seat][ship_of[cell] - 1]
		    && s->cells[seat][cell] != LATTICE_BATTLESHIP_CELL_SUNK)
			return FALSE;
	/* a winner's board must really have lost every ship */
	if (s->ships_left[seat] == 0)
		for (cell = 0; cell < N_CELLS; cell++)
			if (ship_of[cell] != 0 && s->cells[seat][cell] != LATTICE_BATTLESHIP_CELL_SUNK)
				return FALSE;
	return TRUE;
}

/*
 * apply_answer:
 *
 * The answer to the shot in flight.  A "sunk" answer names the ship
 * and lists its cells: all of them shot before or now, in a straight
 * line of the ship's length.
 */
static LatticeGameApply
apply_answer(
	LatticeGame *game,
	BsState     *s,
	guint        seat,
	JsonObject  *content
){
	const gchar *result;
	guint cell;
	guint target;

	target = 1 - s->shooter;
	if (s->pending < 0 || seat != target)
		return LATTICE_GAME_APPLY_REJECT;
	if (!lattice_game_json_uint(content, "cell", N_CELLS - 1, &cell) || (gint)cell != s->pending)
		return LATTICE_GAME_APPLY_REJECT;
	result = lattice_game_json_string(content, "result", 8);
	if (g_strcmp0(result, "miss") == 0)
		s->cells[target][cell] = LATTICE_BATTLESHIP_CELL_MISS;
	else if (g_strcmp0(result, "hit") == 0)
		s->cells[target][cell] = LATTICE_BATTLESHIP_CELL_HIT;
	else if (g_strcmp0(result, "sunk") == 0)
	{
		JsonArray *list;
		guint ship;
		guint n;
		guint i;
		guint lo;
		guint hi;
		guint cells[5];
		gboolean same_row;
		gboolean same_col;

		if (!lattice_game_json_uint(content, "ship", LATTICE_BATTLESHIP_N_SHIPS - 1, &ship) || s->sunk[target][ship])
			return LATTICE_GAME_APPLY_REJECT;
		list = lattice_game_json_array(content, "cells", 5);
		if (list == NULL || json_array_get_length(list) != fleet[ship])
			return LATTICE_GAME_APPLY_REJECT;
		n = fleet[ship];
		lo = N_CELLS;
		hi = 0;
		same_row = TRUE;
		same_col = TRUE;
		for (i = 0; i < n; i++)
		{
			JsonNode *node;
			gint64 v;

			node = json_array_get_element(list, i);
			if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
				return LATTICE_GAME_APPLY_REJECT;
			v = json_node_get_int(node);
			if (v < 0 || v >= N_CELLS)
				return LATTICE_GAME_APPLY_REJECT;
			cells[i] = (guint)v;
			/* every cell already a hit, or the shot in flight */
			if (cells[i] != cell && s->cells[target][cells[i]] != LATTICE_BATTLESHIP_CELL_HIT)
				return LATTICE_GAME_APPLY_REJECT;
			lo = MIN(lo, cells[i]);
			hi = MAX(hi, cells[i]);
			same_row = same_row && cells[i] / LATTICE_BATTLESHIP_SIZE == cells[0] / LATTICE_BATTLESHIP_SIZE;
			same_col = same_col && cells[i] % LATTICE_BATTLESHIP_SIZE == cells[0] % LATTICE_BATTLESHIP_SIZE;
		}
		/* a straight run of exactly n distinct cells */
		if (!((same_row && hi - lo == n - 1) || (same_col && hi - lo == (n - 1) * LATTICE_BATTLESHIP_SIZE)))
			return LATTICE_GAME_APPLY_REJECT;
		for (i = 0; i < n; i++)
			if (cells[i] == cell)
				break;
		if (i == n)
			return LATTICE_GAME_APPLY_REJECT;
		for (i = 0; i < n; i++)
		{
			s->cells[target][cells[i]] = LATTICE_BATTLESHIP_CELL_SUNK;
			s->answered_ship[target][cells[i]] = (gint8)ship;
		}
		s->sunk[target][ship] = TRUE;
		s->ships_left[target]--;
	}
	else
		return LATTICE_GAME_APPLY_REJECT;

	s->pending = -1;
	if (s->ships_left[target] == 0)
	{
		g_autofree gchar *winner = lattice_game_seat_name_internal(game, s->shooter);

		s->winner = (gint)s->shooter;
		s->outcome = lattice_game_sentence_internal(
			g_strdup_printf("%s sank the whole fleet and %s", winner,
			                (gint)s->shooter == lattice_game_get_own_seat(game) ? "win" : "wins"));
		publish_result(game, s);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	s->shooter = target;
	return LATTICE_GAME_APPLY_ACCEPT;
}

static LatticeGameApply
apply_reveal(
	LatticeGame *game,
	BsState     *s,
	guint        seat,
	JsonObject  *content
){
	const gchar *layout;
	const gchar *nonce;
	guint8 ship_of[N_CELLS];
	g_autoptr(GBytes) value = NULL;

	if (lattice_game_get_status(game) != LATTICE_GAME_STATUS_FINISHED || s->verdict[seat] != 0
	    || s->commitment[seat] == NULL)
		return LATTICE_GAME_APPLY_REJECT;
	layout = lattice_game_json_string(content, "layout", MAX_LAYOUT);
	nonce = lattice_game_json_string(content, "nonce", 64);
	if (layout == NULL || nonce == NULL)
		return LATTICE_GAME_APPLY_REJECT;

	/* the board must open the commitment and match every answer */
	value = g_bytes_new(layout, strlen(layout));
	if (!parse_layout(layout, ship_of)
	    || !matrix_game_commitment_verify(s->commitment[seat], nonce, value, NULL)
	    || !check_board(s, seat, ship_of))
		s->verdict[seat] = -1;
	else
		s->verdict[seat] = 1;
	publish_result(game, s);
	return LATTICE_GAME_APPLY_ACCEPT;
}

static LatticeGameApply
bs_apply(
	LatticeGame *game,
	gpointer     state,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	BsState *s;
	gboolean playing;

	s = state;
	playing = lattice_game_get_status(game) == LATTICE_GAME_STATUS_PLAYING;

	if (g_strcmp0(action, "reveal") == 0)
		return apply_reveal(game, s, seat, content);
	if (!playing)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "resign") == 0)
	{
		g_autofree gchar *wins = lattice_game_wins_internal(game, 1 - seat);
		g_autofree gchar *loser = lattice_game_seat_name_internal(game, seat);

		s->winner = (gint)(1 - seat);
		s->outcome = lattice_game_sentence_internal(g_strdup_printf("%s resigned: %s", loser, wins));
		publish_result(game, s);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "commit") == 0)
	{
		const gchar *commitment;

		commitment = lattice_game_json_string(content, "commitment", 64);
		if (s->phase != PHASE_PLACING || s->commitment[seat] != NULL || commitment == NULL)
			return LATTICE_GAME_APPLY_REJECT;
		s->commitment[seat] = g_strdup(commitment);
		if (s->commitment[0] != NULL && s->commitment[1] != NULL)
		{
			s->phase = PHASE_FIRING;
			s->shooter = 0;
		}
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "fire") == 0)
	{
		guint cell;

		if (s->phase != PHASE_FIRING || seat != s->shooter || s->pending >= 0)
			return LATTICE_GAME_APPLY_REJECT;
		if (!lattice_game_json_uint(content, "cell", N_CELLS - 1, &cell)
		    || s->cells[1 - seat][cell] != LATTICE_BATTLESHIP_CELL_EMPTY)
			return LATTICE_GAME_APPLY_REJECT;
		s->cells[1 - seat][cell] = LATTICE_BATTLESHIP_CELL_PENDING;
		s->pending = (gint)cell;
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "answer") == 0)
		return apply_answer(game, s, seat, content);
	return LATTICE_GAME_APPLY_REJECT;
}

/*
 * bs_duties:
 *
 * Answer a shot at the own board; reveal the board once the game is
 * over.  Both only with this client's secrets for the committed board.
 */
static void
bs_duties(
	LatticeGame *game,
	gpointer     state
){
	BsState *s;
	BsSecrets *sec;
	guint own;

	s = state;
	sec = own_secrets(game, s);
	if (sec == NULL || s->commitment[lattice_game_get_own_seat(game)] == NULL)
		return;
	own = (guint)lattice_game_get_own_seat(game);

	if (lattice_game_get_status(game) == LATTICE_GAME_STATUS_FINISHED)
	{
		JsonObject *content;

		if (s->verdict[own] != 0 || !lattice_game_claim_duty_internal(game, "reveal"))
			return;
		content = json_object_new();
		json_object_set_string_member(content, "layout", sec->layout);
		json_object_set_string_member(content, "nonce", sec->nonce);
		lattice_game_emit_action_internal(game, "reveal", content, "Showed their board.", NULL);
		return;
	}

	if (s->phase == PHASE_FIRING && s->pending >= 0 && 1 - s->shooter == own
	    && lattice_game_claim_duty_internal(game, "answer"))
	{
		JsonObject *content;
		g_autofree gchar *name = lattice_battleship_cell_name((guint)s->pending);
		g_autofree gchar *body = NULL;
		guint ship;

		content = json_object_new();
		json_object_set_int_member(content, "cell", s->pending);
		ship = sec->ship_of[s->pending];
		if (ship == 0)
		{
			json_object_set_string_member(content, "result", "miss");
			body = g_strdup_printf("%s: miss", name);
		}
		else
		{
			guint cell;
			guint remaining;

			/* sunk when every other cell of the ship was already hit */
			remaining = 0;
			for (cell = 0; cell < N_CELLS; cell++)
				if (sec->ship_of[cell] == ship && (gint)cell != s->pending
				    && s->cells[own][cell] != LATTICE_BATTLESHIP_CELL_HIT)
					remaining++;
			if (remaining > 0)
			{
				json_object_set_string_member(content, "result", "hit");
				body = g_strdup_printf("%s: hit", name);
			}
			else
			{
				JsonArray *cells;

				cells = json_array_new();
				for (cell = 0; cell < N_CELLS; cell++)
					if (sec->ship_of[cell] == ship)
						json_array_add_int_element(cells, cell);
				json_object_set_string_member(content, "result", "sunk");
				json_object_set_int_member(content, "ship", ship - 1);
				json_object_set_array_member(content, "cells", cells);
				body = g_strdup_printf("%s: hit and sunk (%s)", name, fleet_names[ship - 1]);
			}
		}
		lattice_game_emit_action_internal(game, "answer", content, body, NULL);
	}
}

static gint
bs_turn(
	LatticeGame *game,
	gpointer     state
){
	BsState *s;

	s = state;
	if (s->phase != PHASE_FIRING)
		return -1;
	/* while a shot waits for its answer, the target owes the next action */
	return s->pending >= 0 ? (gint)(1 - s->shooter) : (gint)s->shooter;
}

static gchar *
bs_status_text(
	LatticeGame *game,
	gpointer     state
){
	BsState *s;
	g_autofree gchar *who = NULL;
	gint own;

	s = state;
	own = lattice_game_get_own_seat(game);
	if (s->phase == PHASE_PLACING)
	{
		if (own >= 0 && s->commitment[own] == NULL)
			return g_strdup("Place your fleet");
		return g_strdup("Placing fleets");
	}
	if (own >= 0 && own_secrets(game, s) == NULL)
		return g_strdup("Your board was lost when lattice restarted: you can only resign");
	who = lattice_game_seat_name_internal(game, s->shooter);
	if (s->pending >= 0)
	{
		g_autofree gchar *cell = lattice_battleship_cell_name((guint)s->pending);

		return lattice_game_sentence_internal(g_strdup_printf("%s fired at %s", who, cell));
	}
	return lattice_game_sentence_internal(g_strdup_printf("%s to fire (%u and %u ships afloat)", who,
	                                                      s->ships_left[0], s->ships_left[1]));
}

static gboolean
bs_busy(
	LatticeGame *game,
	gpointer     state
){
	BsState *s;

	s = state;
	return s->pending >= 0;
}

static JsonObject *
bs_secrets_dup(
	gpointer secrets
){
	BsSecrets *s = secrets;
	JsonObject *object = json_object_new();

	json_object_set_string_member(object, "layout", s->layout);
	json_object_set_string_member(object, "nonce", s->nonce);
	json_object_set_string_member(object, "commitment", s->commitment);
	return object;
}

static gpointer
bs_secrets_read(
	JsonObject *object
){
	const gchar *layout = lattice_game_json_string(object, "layout", LATTICE_GAME_MAX_STRING);
	const gchar *nonce = lattice_game_json_string(object, "nonce", LATTICE_GAME_MAX_STRING);
	const gchar *commitment = lattice_game_json_string(object, "commitment", LATTICE_GAME_MAX_STRING);
	BsSecrets *s;

	if (layout == NULL || nonce == NULL || commitment == NULL)
		return NULL;
	s = g_new0(BsSecrets, 1);
	if (!parse_layout(layout, s->ship_of))
	{
		g_free(s);
		return NULL;
	}
	s->layout = g_strdup(layout);
	s->nonce = g_strdup(nonce);
	s->commitment = g_strdup(commitment);
	return s;
}

static const LatticeGameEngine battleship_engine = {
	bs_state_new,
	bs_state_free,
	bs_begin,
	bs_apply,
	bs_duties,
	bs_turn,
	bs_status_text,
	bs_busy,
	NULL,
	bs_secrets_dup,
	bs_secrets_read,
	bs_secrets_free
};

const LatticeGameEngine *
lattice_game_battleship_engine(void)
{
	return &battleship_engine;
}

/* ── Public ──────────────────────────────────────────────────────────── */

/**
 * lattice_game_battleship_needs_layout:
 * @self: a Battleship #LatticeGame
 *
 * Returns: whether this client's player still has to place a fleet
 */
gboolean
lattice_game_battleship_needs_layout(
	LatticeGame *self
){
	BsState *s;
	BsSecrets *sec;
	gint own;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_BATTLESHIP);
	own = lattice_game_get_own_seat(self);
	if (s == NULL || own < 0 || lattice_game_get_status(self) != LATTICE_GAME_STATUS_PLAYING
	    || s->phase != PHASE_PLACING || s->commitment[own] != NULL)
		return FALSE;
	/* a placement already sent and on its way does not count twice */
	sec = lattice_game_get_secrets_internal(self);
	return sec == NULL;
}

/**
 * lattice_game_battleship_place:
 * @self: a Battleship #LatticeGame
 * @layout: the fleet (see lattice_battleship_layout_is_valid())
 * @error: return location for a #GError, or %NULL
 *
 * Commits to a board: sends a salted hash of @layout and keeps the
 * layout itself in memory to answer shots and reveal at the end.
 *
 * Returns: %TRUE when the commitment was sent
 */
gboolean
lattice_game_battleship_place(
	LatticeGame *self,
	const gchar *layout,
	GError     **error
){
	BsSecrets *sec;
	g_autoptr(GBytes) value = NULL;
	JsonObject *content;
	gchar *nonce;
	gchar *commitment;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (!lattice_game_battleship_needs_layout(self))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "There is no fleet to place");
		return FALSE;
	}
	sec = g_new0(BsSecrets, 1);
	if (!parse_layout(layout, sec->ship_of))
	{
		bs_secrets_free(sec);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid fleet layout");
		return FALSE;
	}
	value = g_bytes_new(layout, strlen(layout));
	commitment = matrix_game_commit(value, &nonce, error);
	if (commitment == NULL)
	{
		bs_secrets_free(sec);
		return FALSE;
	}
	sec->layout = g_strdup(layout);
	sec->nonce = nonce;
	sec->commitment = commitment;
	lattice_game_set_secrets_internal(self, sec, bs_secrets_free);

	content = json_object_new();
	json_object_set_string_member(content, "commitment", commitment);
	return lattice_game_emit_action_internal(self, "commit", content, "Placed their fleet.", error);
}

/**
 * lattice_game_battleship_fire:
 * @self: a Battleship #LatticeGame
 * @cell: the target cell on the opponent's board, 0 to 99
 * @error: return location for a #GError, or %NULL
 *
 * Fires at @cell.  It must be this client's turn, no shot in flight,
 * and the cell not shot before (%LATTICE_ERROR_INVALID otherwise).
 *
 * Returns: %TRUE when the shot was sent
 */
gboolean
lattice_game_battleship_fire(
	LatticeGame *self,
	guint        cell,
	GError     **error
){
	BsState *s;
	JsonObject *content;
	g_autofree gchar *name = NULL;
	g_autofree gchar *body = NULL;
	gint own;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_BATTLESHIP);
	own = lattice_game_get_own_seat(self);
	if (s == NULL || own < 0 || lattice_game_get_status(self) != LATTICE_GAME_STATUS_PLAYING
	    || s->phase != PHASE_FIRING || s->shooter != (guint)own || s->pending >= 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "It is not your turn to fire");
		return FALSE;
	}
	if (cell >= N_CELLS || s->cells[1 - own][cell] != LATTICE_BATTLESHIP_CELL_EMPTY)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "That cell was already shot");
		return FALSE;
	}
	name = lattice_battleship_cell_name(cell);
	body = g_strdup_printf("Fired at %s.", name);
	content = json_object_new();
	json_object_set_int_member(content, "cell", cell);
	return lattice_game_emit_action_internal(self, "fire", content, body, error);
}

/**
 * lattice_game_battleship_get_cell:
 * @self: a Battleship #LatticeGame
 * @seat: whose board (0 or 1)
 * @cell: 0 to 99
 *
 * What a cell shows: shots and their answers, and on this client's own
 * board its ships.
 *
 * Returns: the cell's state
 */
LatticeBattleshipCell
lattice_game_battleship_get_cell(
	LatticeGame *self,
	guint        seat,
	guint        cell
){
	BsState *s;
	BsSecrets *sec;
	LatticeBattleshipCell shown;

	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_BATTLESHIP_CELL_EMPTY);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_BATTLESHIP);
	if (s == NULL || seat > 1 || cell >= N_CELLS)
		return LATTICE_BATTLESHIP_CELL_EMPTY;
	shown = (LatticeBattleshipCell)s->cells[seat][cell];
	if (shown == LATTICE_BATTLESHIP_CELL_EMPTY && (gint)seat == lattice_game_get_own_seat(self))
	{
		sec = lattice_game_get_secrets_internal(self);
		if (sec != NULL && sec->ship_of[cell] != 0
		    && (s->commitment[seat] == NULL || g_strcmp0(s->commitment[seat], sec->commitment) == 0))
			return LATTICE_BATTLESHIP_CELL_SHIP;
	}
	return shown;
}

/**
 * lattice_game_battleship_get_ships_left:
 * @self: a Battleship #LatticeGame
 * @seat: whose fleet
 *
 * Returns: how many of @seat's ships are still afloat
 */
guint
lattice_game_battleship_get_ships_left(
	LatticeGame *self,
	guint        seat
){
	BsState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_BATTLESHIP);
	if (s == NULL || seat > 1)
		return 0;
	return s->ships_left[seat];
}
