/* lattice-game.h - games played over Matrix events
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_GAME_H
#define LATTICE_GAME_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

#include "game/lattice-chess.h"

G_BEGIN_DECLS

/**
 * LATTICE_GAME_EVENT_START:
 *
 * The event type that starts a game (one row in the timeline).
 */
#define LATTICE_GAME_EVENT_START "org.lattice.game.start"

/**
 * LATTICE_GAME_EVENT_ACTION:
 *
 * The event type of every move, join and reply in a game; it refers to
 * the start event with an `m.reference` relation.
 */
#define LATTICE_GAME_EVENT_ACTION "org.lattice.game.action"

/**
 * LATTICE_GAME_PROTOCOL_VERSION:
 *
 * The version of the game events this build speaks.
 */
#define LATTICE_GAME_PROTOCOL_VERSION (1)

/**
 * LATTICE_GAME_MAX_CONTENT:
 *
 * The largest event content, in bytes of JSON, a game reads.
 */
#define LATTICE_GAME_MAX_CONTENT (64 * 1024)

/**
 * LATTICE_GAME_MAX_PLAYERS:
 *
 * The most seats any game has.
 */
#define LATTICE_GAME_MAX_PLAYERS (6)

/**
 * LATTICE_GAME_MAX_ACTIONS:
 *
 * The most actions one game accepts; later ones are ignored.
 */
#define LATTICE_GAME_MAX_ACTIONS (20000)

/**
 * LATTICE_BATTLESHIP_SIZE:
 *
 * Rows and columns of a Battleship board; cells are row * size + column.
 */
#define LATTICE_BATTLESHIP_SIZE (10)

/**
 * LATTICE_BATTLESHIP_N_SHIPS:
 *
 * Ships in a fleet: lengths 5, 4, 3, 3 and 2.
 */
#define LATTICE_BATTLESHIP_N_SHIPS (5)

/**
 * LATTICE_CARDS_START_CHIPS:
 *
 * Play chips every player starts a card game with.
 */
#define LATTICE_CARDS_START_CHIPS (1000)

/**
 * LatticeGameKind:
 * @LATTICE_GAME_KIND_CHESS: chess, two players (white is the inviter)
 * @LATTICE_GAME_KIND_BATTLESHIP: Battleship, two players, boards hidden
 *   behind commitments
 * @LATTICE_GAME_KIND_BLACKJACK: blackjack, one to six players against a
 *   dealer that plays by fixed rules; mental-poker deck
 * @LATTICE_GAME_KIND_POKER: no-limit Texas hold'em, two to six players;
 *   mental-poker deck
 *
 * Which game.  Append-only.
 */
typedef enum
{
	LATTICE_GAME_KIND_CHESS,
	LATTICE_GAME_KIND_BATTLESHIP,
	LATTICE_GAME_KIND_BLACKJACK,
	LATTICE_GAME_KIND_POKER
} LatticeGameKind;

GType
lattice_game_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_GAME_KIND (lattice_game_kind_get_type ())

/**
 * LatticeGameStatus:
 * @LATTICE_GAME_STATUS_WAITING: invited players have not all joined
 * @LATTICE_GAME_STATUS_PLAYING: under way
 * @LATTICE_GAME_STATUS_FINISHED: over; lattice_game_dup_result() says how
 * @LATTICE_GAME_STATUS_CANCELLED: declined before it started, or
 *   abandoned
 *
 * Where a game stands.  Append-only.
 */
typedef enum
{
	LATTICE_GAME_STATUS_WAITING,
	LATTICE_GAME_STATUS_PLAYING,
	LATTICE_GAME_STATUS_FINISHED,
	LATTICE_GAME_STATUS_CANCELLED
} LatticeGameStatus;

GType
lattice_game_status_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_GAME_STATUS (lattice_game_status_get_type ())

/**
 * LatticeBattleshipCell:
 * @LATTICE_BATTLESHIP_CELL_EMPTY: nothing known (or open water on the own board)
 * @LATTICE_BATTLESHIP_CELL_SHIP: a ship not yet hit (own board only)
 * @LATTICE_BATTLESHIP_CELL_MISS: a shot into water
 * @LATTICE_BATTLESHIP_CELL_HIT: a shot that hit a ship still afloat
 * @LATTICE_BATTLESHIP_CELL_SUNK: part of a sunk ship
 * @LATTICE_BATTLESHIP_CELL_PENDING: a shot waiting for its answer
 *
 * What a Battleship cell shows.  Append-only.
 */
typedef enum
{
	LATTICE_BATTLESHIP_CELL_EMPTY,
	LATTICE_BATTLESHIP_CELL_SHIP,
	LATTICE_BATTLESHIP_CELL_MISS,
	LATTICE_BATTLESHIP_CELL_HIT,
	LATTICE_BATTLESHIP_CELL_SUNK,
	LATTICE_BATTLESHIP_CELL_PENDING
} LatticeBattleshipCell;

GType
lattice_battleship_cell_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_BATTLESHIP_CELL (lattice_battleship_cell_get_type ())

/**
 * LatticeCardAction:
 * @LATTICE_CARD_ACTION_NONE: nothing
 * @LATTICE_CARD_ACTION_FOLD: poker: give up the hand
 * @LATTICE_CARD_ACTION_CHECK: poker: pass with nothing to call
 * @LATTICE_CARD_ACTION_CALL: poker: match the current bet
 * @LATTICE_CARD_ACTION_RAISE: poker: bet or raise to an amount;
 *   blackjack: place the round's bet
 * @LATTICE_CARD_ACTION_ALL_IN: poker: put in every chip
 * @LATTICE_CARD_ACTION_HIT: blackjack: take a card
 * @LATTICE_CARD_ACTION_STAND: blackjack: take no more cards
 * @LATTICE_CARD_ACTION_DOUBLE: blackjack: double the bet, take one card
 *   and stand
 *
 * What a player may do now (lattice_game_cards_get_actions() is a set
 * of these) and what lattice_game_cards_act() does.  Append-only.
 */
typedef enum /*< flags >*/
{
	LATTICE_CARD_ACTION_NONE   = 0,
	LATTICE_CARD_ACTION_FOLD   = 1 << 0,
	LATTICE_CARD_ACTION_CHECK  = 1 << 1,
	LATTICE_CARD_ACTION_CALL   = 1 << 2,
	LATTICE_CARD_ACTION_RAISE  = 1 << 3,
	LATTICE_CARD_ACTION_ALL_IN = 1 << 4,
	LATTICE_CARD_ACTION_HIT    = 1 << 5,
	LATTICE_CARD_ACTION_STAND  = 1 << 6,
	LATTICE_CARD_ACTION_DOUBLE = 1 << 7
} LatticeCardAction;

GType
lattice_card_action_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CARD_ACTION (lattice_card_action_get_type ())

/* ── Kinds ───────────────────────────────────────────────────────────── */

const gchar *
lattice_game_kind_to_string(
	LatticeGameKind kind
);

gboolean
lattice_game_kind_from_string(
	const gchar     *name,
	LatticeGameKind *out_kind
);

const gchar *
lattice_game_kind_get_title(
	LatticeGameKind kind
);

guint
lattice_game_kind_get_min_players(
	LatticeGameKind kind
);

guint
lattice_game_kind_get_max_players(
	LatticeGameKind kind
);

gchar *
lattice_game_build_start(
	LatticeGameKind      kind,
	const gchar * const *players,
	GError             **error
);

/* ── LatticeGame ─────────────────────────────────────────────────────── */

#define LATTICE_TYPE_GAME (lattice_game_get_type ())

G_DECLARE_FINAL_TYPE(LatticeGame, lattice_game, LATTICE, GAME, GObject)

LatticeGame *
lattice_game_new_from_start(
	const gchar *event_id,
	const gchar *sender,
	const gchar *content_json,
	const gchar *own_user_id,
	GError     **error
);

gboolean
lattice_game_feed(
	LatticeGame *self,
	const gchar *event_id,
	const gchar *sender,
	const gchar *content_json,
	gint64       origin_server_ts,
	GError     **error
);

const gchar *
lattice_game_get_event_id(
	LatticeGame *self
);

LatticeGameKind
lattice_game_get_kind(
	LatticeGame *self
);

LatticeGameStatus
lattice_game_get_status(
	LatticeGame *self
);

guint
lattice_game_get_n_players(
	LatticeGame *self
);

const gchar *
lattice_game_get_player(
	LatticeGame *self,
	guint        seat
);

void
lattice_game_set_player_name(
	LatticeGame *self,
	guint        seat,
	const gchar *name
);

gboolean
lattice_game_get_joined(
	LatticeGame *self,
	guint        seat
);

gint
lattice_game_get_own_seat(
	LatticeGame *self
);

gint
lattice_game_get_turn(
	LatticeGame *self
);

gboolean
lattice_game_is_own_turn(
	LatticeGame *self
);

gboolean
lattice_game_get_busy(
	LatticeGame *self
);

gboolean
lattice_game_is_computing(
	LatticeGame *self
);

guint
lattice_game_get_n_actions(
	LatticeGame *self
);

gchar *
lattice_game_dup_status_text(
	LatticeGame *self
);

gchar *
lattice_game_dup_result(
	LatticeGame *self
);

gboolean
lattice_game_join(
	LatticeGame *self,
	GError     **error
);

gboolean
lattice_game_decline(
	LatticeGame *self,
	GError     **error
);

gboolean
lattice_game_resign(
	LatticeGame *self,
	GError     **error
);

/* ── Chess ───────────────────────────────────────────────────────────── */

LatticeChessPosition *
lattice_game_chess_get_position(
	LatticeGame *self
);

gchar **
lattice_game_chess_dup_moves(
	LatticeGame *self
);

gboolean
lattice_game_chess_pick(
	LatticeGame  *self,
	gint         *selected,
	guint         square,
	gchar       **out_uci,
	gboolean     *out_promotion
);

gboolean
lattice_game_chess_move(
	LatticeGame *self,
	const gchar *uci,
	GError     **error
);

/* ── Battleship ──────────────────────────────────────────────────────── */

guint
lattice_battleship_ship_length(
	guint ship
);

gboolean
lattice_battleship_layout_is_valid(
	const gchar *layout,
	GError     **error
);

gchar *
lattice_battleship_layout_random(
	GError **error
);

gint
lattice_battleship_layout_ship_at(
	const gchar *layout,
	guint        cell
);

gchar *
lattice_battleship_cell_name(
	guint cell
);

gboolean
lattice_game_battleship_needs_layout(
	LatticeGame *self
);

gboolean
lattice_game_battleship_place(
	LatticeGame *self,
	const gchar *layout,
	GError     **error
);

gboolean
lattice_game_battleship_fire(
	LatticeGame *self,
	guint        cell,
	GError     **error
);

LatticeBattleshipCell
lattice_game_battleship_get_cell(
	LatticeGame *self,
	guint        seat,
	guint        cell
);

guint
lattice_game_battleship_get_ships_left(
	LatticeGame *self,
	guint        seat
);

/* ── Cards (blackjack and poker) ─────────────────────────────────────── */

guint
lattice_game_cards_get_hand_number(
	LatticeGame *self
);

LatticeCardAction
lattice_game_cards_get_actions(
	LatticeGame *self
);

gboolean
lattice_game_cards_act(
	LatticeGame       *self,
	LatticeCardAction  action,
	guint              amount,
	GError           **error
);

guint
lattice_game_cards_get_chips(
	LatticeGame *self,
	guint        seat
);

guint
lattice_game_cards_get_bet(
	LatticeGame *self,
	guint        seat
);

guint
lattice_game_cards_get_n_cards(
	LatticeGame *self,
	guint        seat
);

gint
lattice_game_cards_get_card(
	LatticeGame *self,
	guint        seat,
	guint        index
);

gchar *
lattice_game_cards_dup_seat_note(
	LatticeGame *self,
	guint        seat
);

guint
lattice_game_cards_get_n_table_cards(
	LatticeGame *self
);

gint
lattice_game_cards_get_table_card(
	LatticeGame *self,
	guint        index
);

guint
lattice_game_cards_get_pot(
	LatticeGame *self
);

guint
lattice_game_cards_get_to_call(
	LatticeGame *self
);

guint
lattice_game_cards_get_min_raise(
	LatticeGame *self
);

gint
lattice_game_cards_get_button(
	LatticeGame *self
);

gint
lattice_game_cards_get_audit(
	LatticeGame *self,
	guint        seat
);

G_END_DECLS

#endif /* LATTICE_GAME_H */
