/* lattice-chess.h - chess rules for games played over Matrix events
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CHESS_H
#define LATTICE_CHESS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_CHESS_MAX_FEN:
 *
 * The longest FEN string lattice_chess_position_new_from_fen() parses.
 */
#define LATTICE_CHESS_MAX_FEN (128)

/**
 * LatticeChessColor:
 * @LATTICE_CHESS_COLOR_WHITE: white
 * @LATTICE_CHESS_COLOR_BLACK: black
 *
 * A side.  Append-only.
 */
typedef enum
{
	LATTICE_CHESS_COLOR_WHITE,
	LATTICE_CHESS_COLOR_BLACK
} LatticeChessColor;

GType
lattice_chess_color_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CHESS_COLOR (lattice_chess_color_get_type ())

/**
 * LatticeChessStatus:
 * @LATTICE_CHESS_STATUS_PLAYING: the side to move has a legal move
 * @LATTICE_CHESS_STATUS_CHECKMATE: the side to move is checkmated
 * @LATTICE_CHESS_STATUS_STALEMATE: the side to move has no legal move and
 *   is not in check
 * @LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES: fifty moves by each side without
 *   a capture or a pawn move (applied automatically)
 * @LATTICE_CHESS_STATUS_DRAW_MATERIAL: neither side can mate (king against
 *   king, king and a minor piece, or bishops on one colour)
 * @LATTICE_CHESS_STATUS_DRAW_REPETITION: the same position for the third
 *   time (applied automatically)
 *
 * Where a position stands.  Append-only.
 */
typedef enum
{
	LATTICE_CHESS_STATUS_PLAYING,
	LATTICE_CHESS_STATUS_CHECKMATE,
	LATTICE_CHESS_STATUS_STALEMATE,
	LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES,
	LATTICE_CHESS_STATUS_DRAW_MATERIAL,
	LATTICE_CHESS_STATUS_DRAW_REPETITION
} LatticeChessStatus;

GType
lattice_chess_status_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CHESS_STATUS (lattice_chess_status_get_type ())

#define LATTICE_TYPE_CHESS_POSITION (lattice_chess_position_get_type ())

G_DECLARE_FINAL_TYPE(LatticeChessPosition, lattice_chess_position, LATTICE, CHESS_POSITION, GObject)

LatticeChessPosition *
lattice_chess_position_new(void);

LatticeChessPosition *
lattice_chess_position_new_from_fen(
	const gchar *fen,
	GError     **error
);

LatticeChessPosition *
lattice_chess_position_copy(
	LatticeChessPosition *self
);

gchar *
lattice_chess_position_to_fen(
	LatticeChessPosition *self
);

gchar
lattice_chess_position_get_piece(
	LatticeChessPosition *self,
	guint                 square
);

LatticeChessColor
lattice_chess_position_get_side_to_move(
	LatticeChessPosition *self
);

guint
lattice_chess_position_get_fullmove_number(
	LatticeChessPosition *self
);

gboolean
lattice_chess_position_in_check(
	LatticeChessPosition *self
);

LatticeChessStatus
lattice_chess_position_get_status(
	LatticeChessPosition *self
);

gchar **
lattice_chess_position_list_moves(
	LatticeChessPosition *self
);

gchar **
lattice_chess_position_list_moves_from(
	LatticeChessPosition *self,
	guint                 square
);

gboolean
lattice_chess_position_is_legal(
	LatticeChessPosition *self,
	const gchar          *uci
);

gchar *
lattice_chess_position_move_to_san(
	LatticeChessPosition *self,
	const gchar          *uci,
	GError              **error
);

gboolean
lattice_chess_position_play(
	LatticeChessPosition *self,
	const gchar          *uci,
	GError              **error
);

const gchar *
lattice_chess_position_get_last_move(
	LatticeChessPosition *self
);

gboolean
lattice_chess_square_from_name(
	const gchar *name,
	guint       *out_square
);

gchar *
lattice_chess_square_name(
	guint square
);

const gchar *
lattice_chess_piece_symbol(
	gchar piece
);

G_END_DECLS

#endif /* LATTICE_CHESS_H */
