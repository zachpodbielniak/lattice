/* lattice-game-chess.c - the chess engine of LatticeGame
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Seat 0 (the inviter) plays white.  Actions:
 *   move    {"move": "<uci>"}   only the side to move, only a legal move
 *   resign  {}                  either player; the other wins
 * Mate, stalemate and the automatic draws end the game
 * (LatticeChessPosition decides).
 */

#include "lattice.h"
#include "game/lattice-game-private.h"

typedef struct
{
	LatticeChessPosition *position;
	GPtrArray            *san;       /* gchar*, the moves so far */
} ChessState;

static gpointer
chess_state_new(
	LatticeGame *game
){
	ChessState *s;

	s = g_new0(ChessState, 1);
	s->position = lattice_chess_position_new();
	s->san = g_ptr_array_new_with_free_func(g_free);
	return s;
}

static void
chess_state_free(
	gpointer state
){
	ChessState *s;

	s = state;
	g_object_unref(s->position);
	g_ptr_array_unref(s->san);
	g_free(s);
}

static void
chess_begin(
	LatticeGame *game,
	gpointer     state
){
}

/* Ends the game when the position says so. */
static void
check_end(
	LatticeGame *game,
	ChessState  *s
){
	LatticeChessStatus status;
	g_autofree gchar *text = NULL;

	status = lattice_chess_position_get_status(s->position);
	if (status == LATTICE_CHESS_STATUS_PLAYING)
		return;
	switch (status)
	{
	case LATTICE_CHESS_STATUS_CHECKMATE:
	{
		/* the side to move is mated: the other one won */
		g_autofree gchar *wins = lattice_game_wins_internal(
			game, lattice_chess_position_get_side_to_move(s->position) == LATTICE_CHESS_COLOR_WHITE ? 1 : 0);

		text = g_strdup_printf("Checkmate: %s", wins);
		break;
	}
	case LATTICE_CHESS_STATUS_STALEMATE:
		text = g_strdup("Draw by stalemate");
		break;
	case LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES:
		text = g_strdup("Draw by the fifty-move rule");
		break;
	case LATTICE_CHESS_STATUS_DRAW_MATERIAL:
		text = g_strdup("Draw: neither side can mate");
		break;
	case LATTICE_CHESS_STATUS_DRAW_REPETITION:
		text = g_strdup("Draw by threefold repetition");
		break;
	case LATTICE_CHESS_STATUS_PLAYING:
	default:
		return;
	}
	lattice_game_finish_internal(game, LATTICE_GAME_STATUS_FINISHED, text);
}

static LatticeGameApply
chess_apply(
	LatticeGame *game,
	gpointer     state,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	ChessState *s;
	const gchar *uci;
	gchar *san;
	guint to_move;

	s = state;
	if (lattice_game_get_status(game) != LATTICE_GAME_STATUS_PLAYING)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "resign") == 0)
	{
		g_autofree gchar *wins = lattice_game_wins_internal(game, seat == 0 ? 1 : 0);
		g_autofree gchar *loser = lattice_game_seat_name_internal(game, seat);
		g_autofree gchar *text = lattice_game_sentence_internal(g_strdup_printf("%s resigned: %s", loser, wins));

		lattice_game_finish_internal(game, LATTICE_GAME_STATUS_FINISHED, text);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "move") != 0)
		return LATTICE_GAME_APPLY_REJECT;

	to_move = lattice_chess_position_get_side_to_move(s->position) == LATTICE_CHESS_COLOR_WHITE ? 0 : 1;
	if (seat != to_move)
		return LATTICE_GAME_APPLY_REJECT;
	uci = lattice_game_json_string(content, "move", 5);
	if (uci == NULL || !lattice_chess_position_is_legal(s->position, uci))
		return LATTICE_GAME_APPLY_REJECT;

	san = lattice_chess_position_move_to_san(s->position, uci, NULL);
	if (!lattice_chess_position_play(s->position, uci, NULL))
	{
		g_free(san);
		return LATTICE_GAME_APPLY_REJECT;
	}
	g_ptr_array_add(s->san, san);
	check_end(game, s);
	return LATTICE_GAME_APPLY_ACCEPT;
}

static gint
chess_turn(
	LatticeGame *game,
	gpointer     state
){
	ChessState *s;

	s = state;
	return lattice_chess_position_get_side_to_move(s->position) == LATTICE_CHESS_COLOR_WHITE ? 0 : 1;
}

static gchar *
chess_status_text(
	LatticeGame *game,
	gpointer     state
){
	ChessState *s;
	g_autofree gchar *who = NULL;
	gboolean white;

	s = state;
	white = lattice_chess_position_get_side_to_move(s->position) == LATTICE_CHESS_COLOR_WHITE;
	who = lattice_game_seat_name_internal(game, white ? 0 : 1);
	return g_strdup_printf("Move %u: %s to move (%s)%s",
	                       lattice_chess_position_get_fullmove_number(s->position),
	                       who, white ? "white" : "black",
	                       lattice_chess_position_in_check(s->position) ? ", in check" : "");
}

static const LatticeGameEngine chess_engine = {
	chess_state_new,
	chess_state_free,
	chess_begin,
	chess_apply,
	NULL,
	chess_turn,
	chess_status_text,
	NULL,
	NULL,
	NULL,
	NULL,
	NULL
};

const LatticeGameEngine *
lattice_game_chess_engine(void)
{
	return &chess_engine;
}

/**
 * lattice_game_chess_pick:
 * @self: a chess #LatticeGame
 * @selected: (inout): the square (0 to 63) of the piece that is picked up, or -1
 * @square: the square that was chosen now
 * @out_uci: (out) (optional) (nullable) (transfer full): the move this makes, for
 *   lattice_game_chess_move(), or %NULL when it only picks up or puts back
 * @out_promotion: (out) (optional): whether a pawn reaches the last rank with it: the
 *   piece it becomes (one of `q`, `r`, `b`, `n`) is asked for and appended to @out_uci
 *
 * Moving a piece by two choices, a click or a key each: the first picks up
 * one of the own pieces, the second puts it down.  Where it cannot go it is
 * put back, or another own piece is picked up instead.  Nothing is sent.
 *
 * Returns: %TRUE when @out_uci is a legal move
 */
gboolean
lattice_game_chess_pick(
	LatticeGame  *self,
	gint         *selected,
	guint         square,
	gchar       **out_uci,
	gboolean     *out_promotion
){
	LatticeChessPosition *position;
	gint own;
	gint from;
	gchar piece;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(selected != NULL, FALSE);

	if (out_uci != NULL)
		*out_uci = NULL;
	if (out_promotion != NULL)
		*out_promotion = FALSE;
	position = lattice_game_chess_get_position(self);
	own = lattice_game_get_own_seat(self);
	from = *selected;
	*selected = -1;
	if (position == NULL || own < 0 || square > 63 || !lattice_game_is_own_turn(self))
		return FALSE;
	if (from >= 0 && from < 64 && (guint)from != square)
	{
		g_autofree gchar *a = lattice_chess_square_name((guint)from);
		g_autofree gchar *b = lattice_chess_square_name(square);
		g_autofree gchar *uci = g_strconcat(a, b, NULL);
		g_autofree gchar *queen = g_strconcat(uci, "q", NULL);
		gboolean promotion = lattice_chess_position_is_legal(position, queen);

		if (promotion || lattice_chess_position_is_legal(position, uci))
		{
			if (out_uci != NULL)
				*out_uci = g_steal_pointer(&uci);
			if (out_promotion != NULL)
				*out_promotion = promotion;
			return TRUE;
		}
	}
	piece = lattice_chess_position_get_piece(position, square);
	if (piece != '\0' && from != (gint)square && (own == 0 ? g_ascii_isupper(piece) : g_ascii_islower(piece)))
		*selected = (gint)square;
	return FALSE;
}

/**
 * lattice_game_chess_get_position:
 * @self: a chess #LatticeGame
 *
 * The current position (white is seat 0).  It changes as moves arrive:
 * read it again after #LatticeGame::changed, and do not play moves on
 * it; use lattice_game_chess_move().
 *
 * Returns: (transfer none) (nullable): the position, or %NULL when
 *   @self is not chess
 */
LatticeChessPosition *
lattice_game_chess_get_position(
	LatticeGame *self
){
	ChessState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_CHESS);
	return s != NULL ? s->position : NULL;
}

/**
 * lattice_game_chess_dup_moves:
 * @self: a chess #LatticeGame
 *
 * Returns: (transfer full) (array zero-terminated=1): the moves played
 *   so far in SAN, white's first
 */
gchar **
lattice_game_chess_dup_moves(
	LatticeGame *self
){
	ChessState *s;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	out = g_ptr_array_new();
	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_CHESS);
	for (i = 0; s != NULL && i < s->san->len; i++)
		g_ptr_array_add(out, g_strdup(g_ptr_array_index(s->san, i)));
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * lattice_game_chess_move:
 * @self: a chess #LatticeGame
 * @uci: the move in UCI ("e2e4", "e7e8q")
 * @error: return location for a #GError, or %NULL
 *
 * Sends a move.  It must be this client's turn and the move legal
 * (%LATTICE_ERROR_INVALID otherwise); the board changes when the move
 * comes back from the server.
 *
 * Returns: %TRUE when the move was sent
 */
gboolean
lattice_game_chess_move(
	LatticeGame *self,
	const gchar *uci,
	GError     **error
){
	ChessState *s;
	JsonObject *content;
	g_autofree gchar *san = NULL;
	g_autofree gchar *body = NULL;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_CHESS);
	if (s == NULL || lattice_game_get_status(self) != LATTICE_GAME_STATUS_PLAYING || !lattice_game_is_own_turn(self))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "It is not your move");
		return FALSE;
	}
	san = lattice_chess_position_move_to_san(s->position, uci, error);
	if (san == NULL)
		return FALSE;
	content = json_object_new();
	json_object_set_string_member(content, "move", uci);
	body = g_strdup_printf("%u%s %s", lattice_chess_position_get_fullmove_number(s->position),
	                       lattice_chess_position_get_side_to_move(s->position) == LATTICE_CHESS_COLOR_WHITE
	                       ? "." : "...", san);
	return lattice_game_emit_action_internal(self, "move", content, body, error);
}
