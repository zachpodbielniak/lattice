/* lattice-chess.c - chess rules for games played over Matrix events
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A complete rules engine: legal move generation (castling, en passant,
 * promotion), check, checkmate, stalemate and the automatic draws
 * (fifty moves, threefold repetition, insufficient material), FEN in and
 * out, and SAN for display.  Moves travel as UCI ("e2e4", "e7e8q"): one
 * spelling per move, so every client agrees on what was played.
 *
 * Squares are numbered a1 = 0, b1 = 1, ... h8 = 63 (rank * 8 + file).
 * A piece is a FEN letter: "PNBRQK" for white, "pnbrqk" for black, and
 * '\0' for an empty square.
 */

#include "lattice.h"

#include <string.h>

/* castling rights, as bits */
#define CASTLE_WK (1u)
#define CASTLE_WQ (2u)
#define CASTLE_BK (4u)
#define CASTLE_BQ (8u)

#define NO_SQUARE (-1)

typedef struct
{
	gchar    board[64];
	gboolean white;       /* white to move */
	guint    castling;
	gint     ep;          /* en-passant target square, or NO_SQUARE */
	guint    halfmove;
	guint    fullmove;
} Pos;

typedef struct
{
	guint8 from;
	guint8 to;
	gchar  promo;         /* lowercase 'q', 'r', 'b', 'n', or 0 */
} Move;

struct _LatticeChessPosition
{
	GObject     parent_instance;

	Pos         pos;
	GHashTable *seen;        /* repetition key -> count (GUINT_TO_POINTER) */
	gchar      *last_move;   /* UCI of the move that led here, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeChessPosition, lattice_chess_position, G_TYPE_OBJECT)

G_DEFINE_ENUM_TYPE(LatticeChessColor, lattice_chess_color,
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_COLOR_WHITE, "white"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_COLOR_BLACK, "black"))

G_DEFINE_ENUM_TYPE(LatticeChessStatus, lattice_chess_status,
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_PLAYING, "playing"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_CHECKMATE, "checkmate"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_STALEMATE, "stalemate"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES, "draw-fifty-moves"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_DRAW_MATERIAL, "draw-material"),
	G_DEFINE_ENUM_VALUE(LATTICE_CHESS_STATUS_DRAW_REPETITION, "draw-repetition"))

/* ── Small helpers ───────────────────────────────────────────────────── */

#define FILE_OF(sq) ((gint)(sq) % 8)
#define RANK_OF(sq) ((gint)(sq) / 8)

static gboolean
is_white_piece(
	gchar p
){
	return p >= 'A' && p <= 'Z';
}

static gboolean
is_black_piece(
	gchar p
){
	return p >= 'a' && p <= 'z';
}

/* Whether @p belongs to the side @white. */
static gboolean
is_own(
	gchar    p,
	gboolean white
){
	return white ? is_white_piece(p) : is_black_piece(p);
}

static gboolean
is_enemy(
	gchar    p,
	gboolean white
){
	return white ? is_black_piece(p) : is_white_piece(p);
}

/* The square @df files and @dr ranks from @sq, or NO_SQUARE off the board. */
static gint
offset(
	gint sq,
	gint df,
	gint dr
){
	gint f;
	gint r;

	f = FILE_OF(sq) + df;
	r = RANK_OF(sq) + dr;
	if (f < 0 || f > 7 || r < 0 || r > 7)
		return NO_SQUARE;
	return r * 8 + f;
}

static const gint knight_steps[8][2] = {
	{ 1, 2 }, { 2, 1 }, { 2, -1 }, { 1, -2 }, { -1, -2 }, { -2, -1 }, { -2, 1 }, { -1, 2 }
};
static const gint king_steps[8][2] = {
	{ 1, 0 }, { 1, 1 }, { 0, 1 }, { -1, 1 }, { -1, 0 }, { -1, -1 }, { 0, -1 }, { 1, -1 }
};
static const gint rook_dirs[4][2] = { { 1, 0 }, { -1, 0 }, { 0, 1 }, { 0, -1 } };
static const gint bishop_dirs[4][2] = { { 1, 1 }, { 1, -1 }, { -1, 1 }, { -1, -1 } };

/* ── Attacks ─────────────────────────────────────────────────────────── */

/*
 * attacked_by:
 *
 * Whether square @sq is attacked by a piece of side @by_white.  Looks
 * outward from @sq for each kind of attacker.
 */
static gboolean
attacked_by(
	const Pos *p,
	gint       sq,
	gboolean   by_white
){
	gint i;
	gint t;
	gchar pawn;
	gchar knight;
	gchar king;
	gchar rook;
	gchar bishop;
	gchar queen;
	gint pawn_dr;

	pawn = by_white ? 'P' : 'p';
	knight = by_white ? 'N' : 'n';
	king = by_white ? 'K' : 'k';
	rook = by_white ? 'R' : 'r';
	bishop = by_white ? 'B' : 'b';
	queen = by_white ? 'Q' : 'q';

	/* a white pawn attacks upward, so it sits one rank below @sq */
	pawn_dr = by_white ? -1 : 1;
	t = offset(sq, -1, pawn_dr);
	if (t != NO_SQUARE && p->board[t] == pawn)
		return TRUE;
	t = offset(sq, 1, pawn_dr);
	if (t != NO_SQUARE && p->board[t] == pawn)
		return TRUE;

	for (i = 0; i < 8; i++)
	{
		t = offset(sq, knight_steps[i][0], knight_steps[i][1]);
		if (t != NO_SQUARE && p->board[t] == knight)
			return TRUE;
		t = offset(sq, king_steps[i][0], king_steps[i][1]);
		if (t != NO_SQUARE && p->board[t] == king)
			return TRUE;
	}

	/* sliders: walk each ray to the first piece */
	for (i = 0; i < 4; i++)
	{
		t = sq;
		while ((t = offset(t, rook_dirs[i][0], rook_dirs[i][1])) != NO_SQUARE)
		{
			if (p->board[t] == '\0')
				continue;
			if (p->board[t] == rook || p->board[t] == queen)
				return TRUE;
			break;
		}
		t = sq;
		while ((t = offset(t, bishop_dirs[i][0], bishop_dirs[i][1])) != NO_SQUARE)
		{
			if (p->board[t] == '\0')
				continue;
			if (p->board[t] == bishop || p->board[t] == queen)
				return TRUE;
			break;
		}
	}
	return FALSE;
}

static gint
find_king(
	const Pos *p,
	gboolean   white
){
	gint sq;
	gchar king;

	king = white ? 'K' : 'k';
	for (sq = 0; sq < 64; sq++)
		if (p->board[sq] == king)
			return sq;
	return NO_SQUARE;
}

static gboolean
side_in_check(
	const Pos *p,
	gboolean   white
){
	gint k;

	k = find_king(p, white);
	return k != NO_SQUARE && attacked_by(p, k, !white);
}

/* ── Making moves ────────────────────────────────────────────────────── */

/*
 * make_move:
 *
 * Plays @m on @p without checking legality: moves the piece, takes en
 * passant, promotes, moves the rook of a castle, and updates castling
 * rights, the en-passant square and the clocks.
 */
static void
make_move(
	Pos        *p,
	const Move *m
){
	gchar piece;
	gchar captured;
	gboolean white;

	white = p->white;
	piece = p->board[m->from];
	captured = p->board[m->to];

	/* en passant: a pawn moving diagonally onto the empty target */
	if ((piece == 'P' || piece == 'p') && (gint)m->to == p->ep && captured == '\0'
	    && FILE_OF(m->from) != FILE_OF(m->to))
	{
		gint victim;

		victim = offset(m->to, 0, white ? -1 : 1);
		if (victim != NO_SQUARE)
			p->board[victim] = '\0';
		captured = white ? 'p' : 'P';
	}

	p->board[m->to] = piece;
	p->board[m->from] = '\0';

	if (m->promo != '\0')
		p->board[m->to] = white ? g_ascii_toupper(m->promo) : m->promo;

	/* castling: the king moved two files; bring the rook across */
	if ((piece == 'K' || piece == 'k') && ABS(FILE_OF(m->to) - FILE_OF(m->from)) == 2)
	{
		gint rank;

		rank = RANK_OF(m->from) * 8;
		if (FILE_OF(m->to) == 6)
		{
			p->board[rank + 5] = p->board[rank + 7];
			p->board[rank + 7] = '\0';
		}
		else
		{
			p->board[rank + 3] = p->board[rank + 0];
			p->board[rank + 0] = '\0';
		}
	}

	/* rights go when the king or a rook leaves home, or a rook is taken */
	if (piece == 'K')
		p->castling &= ~(CASTLE_WK | CASTLE_WQ);
	if (piece == 'k')
		p->castling &= ~(CASTLE_BK | CASTLE_BQ);
	if (m->from == 0 || m->to == 0)
		p->castling &= ~CASTLE_WQ;
	if (m->from == 7 || m->to == 7)
		p->castling &= ~CASTLE_WK;
	if (m->from == 56 || m->to == 56)
		p->castling &= ~CASTLE_BQ;
	if (m->from == 63 || m->to == 63)
		p->castling &= ~CASTLE_BK;

	/* a double pawn push leaves an en-passant target behind it */
	p->ep = NO_SQUARE;
	if ((piece == 'P' || piece == 'p') && ABS(RANK_OF(m->to) - RANK_OF(m->from)) == 2)
		p->ep = (m->from + m->to) / 2;

	if (piece == 'P' || piece == 'p' || captured != '\0')
		p->halfmove = 0;
	else
		p->halfmove++;
	if (!white)
		p->fullmove++;
	p->white = !white;
}

/* ── Move generation ─────────────────────────────────────────────────── */

static void
add_move(
	GArray *moves,
	gint    from,
	gint    to,
	gchar   promo
){
	Move m;

	m.from = (guint8)from;
	m.to = (guint8)to;
	m.promo = promo;
	g_array_append_val(moves, m);
}

/* A pawn move, expanded into the four promotions on the last rank. */
static void
add_pawn_move(
	GArray *moves,
	gint    from,
	gint    to
){
	if (RANK_OF(to) == 0 || RANK_OF(to) == 7)
	{
		add_move(moves, from, to, 'q');
		add_move(moves, from, to, 'r');
		add_move(moves, from, to, 'b');
		add_move(moves, from, to, 'n');
	}
	else
		add_move(moves, from, to, '\0');
}

static void
gen_slides(
	const Pos *p,
	GArray    *moves,
	gint       from,
	const gint dirs[4][2]
){
	gint i;
	gint t;

	for (i = 0; i < 4; i++)
	{
		t = from;
		while ((t = offset(t, dirs[i][0], dirs[i][1])) != NO_SQUARE)
		{
			if (is_own(p->board[t], p->white))
				break;
			add_move(moves, from, t, '\0');
			if (p->board[t] != '\0')
				break;
		}
	}
}

/*
 * gen_castles:
 *
 * Castling for the side to move: the right still held, the squares
 * between king and rook empty, and the king neither in check nor
 * crossing an attacked square (the landing square is left to the
 * legality filter).
 */
static void
gen_castles(
	const Pos *p,
	GArray    *moves
){
	gint home;
	guint king_side;
	guint queen_side;
	gchar king;
	gchar rook;

	home = p->white ? 4 : 60;
	king = p->white ? 'K' : 'k';
	rook = p->white ? 'R' : 'r';
	king_side = p->white ? CASTLE_WK : CASTLE_BK;
	queen_side = p->white ? CASTLE_WQ : CASTLE_BQ;
	if (p->board[home] != king || attacked_by(p, home, !p->white))
		return;
	if ((p->castling & king_side) && p->board[home + 3] == rook
	    && p->board[home + 1] == '\0' && p->board[home + 2] == '\0'
	    && !attacked_by(p, home + 1, !p->white))
		add_move(moves, home, home + 2, '\0');
	if ((p->castling & queen_side) && p->board[home - 4] == rook
	    && p->board[home - 1] == '\0' && p->board[home - 2] == '\0' && p->board[home - 3] == '\0'
	    && !attacked_by(p, home - 1, !p->white))
		add_move(moves, home, home - 2, '\0');
}

/* Every pseudo-legal move of the side to move (own king may hang). */
static void
gen_pseudo(
	const Pos *p,
	GArray    *moves
){
	gint sq;
	gint i;
	gint t;
	gint dir;
	gint start_rank;

	dir = p->white ? 1 : -1;
	start_rank = p->white ? 1 : 6;
	for (sq = 0; sq < 64; sq++)
	{
		gchar piece;

		piece = p->board[sq];
		if (!is_own(piece, p->white))
			continue;
		switch (g_ascii_toupper(piece))
		{
		case 'P':
			t = offset(sq, 0, dir);
			if (t != NO_SQUARE && p->board[t] == '\0')
			{
				add_pawn_move(moves, sq, t);
				if (RANK_OF(sq) == start_rank)
				{
					gint t2;

					t2 = offset(sq, 0, 2 * dir);
					if (p->board[t2] == '\0')
						add_move(moves, sq, t2, '\0');
				}
			}
			for (i = -1; i <= 1; i += 2)
			{
				t = offset(sq, i, dir);
				if (t == NO_SQUARE)
					continue;
				if (is_enemy(p->board[t], p->white) || t == p->ep)
					add_pawn_move(moves, sq, t);
			}
			break;
		case 'N':
			for (i = 0; i < 8; i++)
			{
				t = offset(sq, knight_steps[i][0], knight_steps[i][1]);
				if (t != NO_SQUARE && !is_own(p->board[t], p->white))
					add_move(moves, sq, t, '\0');
			}
			break;
		case 'K':
			for (i = 0; i < 8; i++)
			{
				t = offset(sq, king_steps[i][0], king_steps[i][1]);
				if (t != NO_SQUARE && !is_own(p->board[t], p->white))
					add_move(moves, sq, t, '\0');
			}
			break;
		case 'B':
			gen_slides(p, moves, sq, bishop_dirs);
			break;
		case 'R':
			gen_slides(p, moves, sq, rook_dirs);
			break;
		case 'Q':
			gen_slides(p, moves, sq, bishop_dirs);
			gen_slides(p, moves, sq, rook_dirs);
			break;
		default:
			break;
		}
	}
	gen_castles(p, moves);
}

/*
 * gen_legal:
 *
 * The legal moves: every pseudo-legal move that does not leave the
 * mover's own king attacked.
 *
 * Returns: (transfer full): an array of Move
 */
static GArray *
gen_legal(
	const Pos *p
){
	GArray *pseudo;
	GArray *legal;
	guint i;

	pseudo = g_array_new(FALSE, FALSE, sizeof(Move));
	legal = g_array_new(FALSE, FALSE, sizeof(Move));
	gen_pseudo(p, pseudo);
	for (i = 0; i < pseudo->len; i++)
	{
		Pos next;
		const Move *m;

		m = &g_array_index(pseudo, Move, i);
		next = *p;
		make_move(&next, m);
		if (!side_in_check(&next, p->white))
			g_array_append_val(legal, *m);
	}
	g_array_unref(pseudo);
	return legal;
}

/* ── UCI and keys ────────────────────────────────────────────────────── */

static gchar *
move_to_uci(
	const Move *m
){
	g_autofree gchar *from = lattice_chess_square_name(m->from);
	g_autofree gchar *to = lattice_chess_square_name(m->to);

	if (m->promo != '\0')
		return g_strdup_printf("%s%s%c", from, to, m->promo);
	return g_strdup_printf("%s%s", from, to);
}

/*
 * parse_uci:
 *
 * Reads "e2e4" or "e7e8q" (lowercase promotion piece) into @out.
 * Says nothing about legality.
 */
static gboolean
parse_uci(
	const gchar *uci,
	Move        *out
){
	gchar sq[3];
	guint from;
	guint to;
	gsize len;

	if (uci == NULL)
		return FALSE;
	len = strnlen(uci, 6);
	if (len != 4 && len != 5)
		return FALSE;
	sq[2] = '\0';
	sq[0] = uci[0];
	sq[1] = uci[1];
	if (!lattice_chess_square_from_name(sq, &from))
		return FALSE;
	sq[0] = uci[2];
	sq[1] = uci[3];
	if (!lattice_chess_square_from_name(sq, &to))
		return FALSE;
	out->from = (guint8)from;
	out->to = (guint8)to;
	out->promo = '\0';
	if (len == 5)
	{
		if (strchr("qrbn", uci[4]) == NULL || uci[4] == '\0')
			return FALSE;
		out->promo = uci[4];
	}
	return TRUE;
}

/* The matching legal move for @uci, or FALSE. */
static gboolean
find_legal(
	const Pos   *p,
	const gchar *uci,
	Move        *out
){
	g_autoptr(GArray) legal = NULL;
	Move want;
	guint i;

	if (!parse_uci(uci, &want))
		return FALSE;
	legal = gen_legal(p);
	for (i = 0; i < legal->len; i++)
	{
		const Move *m;

		m = &g_array_index(legal, Move, i);
		if (m->from == want.from && m->to == want.to && m->promo == want.promo)
		{
			*out = *m;
			return TRUE;
		}
	}
	return FALSE;
}

/*
 * ep_capturable:
 *
 * Whether the side to move has a pawn next to the en-passant target's
 * victim, i.e. whether the en-passant square matters for repetition
 * and FEN.
 */
static gboolean
ep_capturable(
	const Pos *p
){
	gint from_rank;
	gint i;
	gchar pawn;

	if (p->ep == NO_SQUARE)
		return FALSE;
	pawn = p->white ? 'P' : 'p';
	from_rank = p->white ? -1 : 1;
	for (i = -1; i <= 1; i += 2)
	{
		gint t;

		t = offset(p->ep, i, from_rank);
		if (t != NO_SQUARE && p->board[t] == pawn)
			return TRUE;
	}
	return FALSE;
}

/*
 * fen_fields:
 *
 * The first four FEN fields (placement, side, castling, en passant):
 * the identity of a position for repetition.
 */
static gchar *
fen_fields(
	const Pos *p
){
	GString *out;
	gint rank;
	gint file;

	out = g_string_new(NULL);
	for (rank = 7; rank >= 0; rank--)
	{
		gint empty;

		empty = 0;
		for (file = 0; file < 8; file++)
		{
			gchar c;

			c = p->board[rank * 8 + file];
			if (c == '\0')
			{
				empty++;
				continue;
			}
			if (empty > 0)
				g_string_append_printf(out, "%d", empty);
			empty = 0;
			g_string_append_c(out, c);
		}
		if (empty > 0)
			g_string_append_printf(out, "%d", empty);
		if (rank > 0)
			g_string_append_c(out, '/');
	}
	g_string_append(out, p->white ? " w " : " b ");
	if (p->castling == 0)
		g_string_append_c(out, '-');
	if (p->castling & CASTLE_WK)
		g_string_append_c(out, 'K');
	if (p->castling & CASTLE_WQ)
		g_string_append_c(out, 'Q');
	if (p->castling & CASTLE_BK)
		g_string_append_c(out, 'k');
	if (p->castling & CASTLE_BQ)
		g_string_append_c(out, 'q');
	if (ep_capturable(p))
	{
		g_autofree gchar *ep = lattice_chess_square_name((guint)p->ep);

		g_string_append_printf(out, " %s", ep);
	}
	else
		g_string_append(out, " -");
	return g_string_free(out, FALSE);
}

static void
note_position(
	LatticeChessPosition *self
){
	gchar *key;
	guint count;

	key = fen_fields(&self->pos);
	count = GPOINTER_TO_UINT(g_hash_table_lookup(self->seen, key));
	g_hash_table_replace(self->seen, key, GUINT_TO_POINTER(count + 1));
}

/* ── Object ──────────────────────────────────────────────────────────── */

static void
lattice_chess_position_finalize(
	GObject *object
){
	LatticeChessPosition *self;

	self = LATTICE_CHESS_POSITION(object);
	g_hash_table_unref(self->seen);
	g_free(self->last_move);
	G_OBJECT_CLASS(lattice_chess_position_parent_class)->finalize(object);
}

static void
lattice_chess_position_class_init(
	LatticeChessPositionClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_chess_position_finalize;
}

static void
lattice_chess_position_init(
	LatticeChessPosition *self
){
	self->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->pos.ep = NO_SQUARE;
	self->pos.fullmove = 1;
	self->pos.white = TRUE;
}

/**
 * lattice_chess_position_new:
 *
 * The standard starting position, white to move.
 *
 * Returns: (transfer full): a new #LatticeChessPosition
 */
LatticeChessPosition *
lattice_chess_position_new(void)
{
	LatticeChessPosition *self;

	self = lattice_chess_position_new_from_fen("rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1", NULL);
	g_assert(self != NULL);
	return self;
}

/*
 * parse_placement:
 *
 * The first FEN field into @p->board.  Exactly eight ranks of eight
 * squares, known piece letters only.
 */
static gboolean
parse_placement(
	Pos         *p,
	const gchar *field
){
	gint rank;
	gint file;
	const gchar *c;

	memset(p->board, 0, sizeof(p->board));
	rank = 7;
	file = 0;
	for (c = field; *c != '\0'; c++)
	{
		if (*c == '/')
		{
			if (file != 8 || rank == 0)
				return FALSE;
			rank--;
			file = 0;
		}
		else if (*c >= '1' && *c <= '8')
		{
			file += *c - '0';
			if (file > 8)
				return FALSE;
		}
		else if (strchr("PNBRQKpnbrqk", *c) != NULL)
		{
			if (file > 7)
				return FALSE;
			p->board[rank * 8 + file] = *c;
			file++;
		}
		else
			return FALSE;
	}
	return rank == 0 && file == 8;
}

/**
 * lattice_chess_position_new_from_fen:
 * @fen: a FEN string (the last two fields are optional)
 * @error: return location for a #GError, or %NULL
 *
 * Parses a position.  It must be playable: one king per side, no pawn
 * on the first or last rank, and the side not to move not in check.
 * Anything else fails with %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the position, or %NULL on error
 */
LatticeChessPosition *
lattice_chess_position_new_from_fen(
	const gchar *fen,
	GError     **error
){
	g_autoptr(LatticeChessPosition) self = NULL;
	g_auto(GStrv) fields = NULL;
	guint n;
	guint i;
	gint kings_w;
	gint kings_b;
	gint sq;

	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	if (fen == NULL || strnlen(fen, LATTICE_CHESS_MAX_FEN + 1) > LATTICE_CHESS_MAX_FEN)
		goto invalid;
	fields = g_strsplit(fen, " ", -1);
	n = g_strv_length(fields);
	if (n != 4 && n != 6)
		goto invalid;

	self = g_object_new(LATTICE_TYPE_CHESS_POSITION, NULL);
	if (!parse_placement(&self->pos, fields[0]))
		goto invalid;

	if (g_strcmp0(fields[1], "w") == 0)
		self->pos.white = TRUE;
	else if (g_strcmp0(fields[1], "b") == 0)
		self->pos.white = FALSE;
	else
		goto invalid;

	self->pos.castling = 0;
	if (g_strcmp0(fields[2], "-") != 0)
	{
		if (fields[2][0] == '\0')
			goto invalid;
		for (i = 0; fields[2][i] != '\0'; i++)
		{
			switch (fields[2][i])
			{
			case 'K': self->pos.castling |= CASTLE_WK; break;
			case 'Q': self->pos.castling |= CASTLE_WQ; break;
			case 'k': self->pos.castling |= CASTLE_BK; break;
			case 'q': self->pos.castling |= CASTLE_BQ; break;
			default: goto invalid;
			}
		}
	}

	self->pos.ep = NO_SQUARE;
	if (g_strcmp0(fields[3], "-") != 0)
	{
		guint ep;

		if (!lattice_chess_square_from_name(fields[3], &ep) || (RANK_OF(ep) != 2 && RANK_OF(ep) != 5))
			goto invalid;
		self->pos.ep = (gint)ep;
	}

	self->pos.halfmove = 0;
	self->pos.fullmove = 1;
	if (n == 6)
	{
		guint64 half;
		guint64 full;

		if (!g_ascii_string_to_unsigned(fields[4], 10, 0, 10000, &half, NULL)
		    || !g_ascii_string_to_unsigned(fields[5], 10, 1, 10000, &full, NULL))
			goto invalid;
		self->pos.halfmove = (guint)half;
		self->pos.fullmove = (guint)full;
	}

	/* playable: one king each, no pawns on the back ranks, and the
	 * side that just moved is not left in check */
	kings_w = 0;
	kings_b = 0;
	for (sq = 0; sq < 64; sq++)
	{
		gchar c;

		c = self->pos.board[sq];
		if (c == 'K')
			kings_w++;
		if (c == 'k')
			kings_b++;
		if ((c == 'P' || c == 'p') && (RANK_OF(sq) == 0 || RANK_OF(sq) == 7))
			goto invalid;
	}
	if (kings_w != 1 || kings_b != 1 || side_in_check(&self->pos, !self->pos.white))
		goto invalid;

	/* castling rights only where king and rook still stand */
	if (self->pos.board[4] != 'K')
		self->pos.castling &= ~(CASTLE_WK | CASTLE_WQ);
	if (self->pos.board[7] != 'R')
		self->pos.castling &= ~CASTLE_WK;
	if (self->pos.board[0] != 'R')
		self->pos.castling &= ~CASTLE_WQ;
	if (self->pos.board[60] != 'k')
		self->pos.castling &= ~(CASTLE_BK | CASTLE_BQ);
	if (self->pos.board[63] != 'r')
		self->pos.castling &= ~CASTLE_BK;
	if (self->pos.board[56] != 'r')
		self->pos.castling &= ~CASTLE_BQ;

	note_position(self);
	return g_steal_pointer(&self);

invalid:
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a valid chess position");
	return NULL;
}

/**
 * lattice_chess_position_copy:
 * @self: a #LatticeChessPosition
 *
 * A copy, with its repetition history, to try moves on.
 *
 * Returns: (transfer full): the copy
 */
LatticeChessPosition *
lattice_chess_position_copy(
	LatticeChessPosition *self
){
	LatticeChessPosition *copy;
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);

	copy = g_object_new(LATTICE_TYPE_CHESS_POSITION, NULL);
	copy->pos = self->pos;
	copy->last_move = g_strdup(self->last_move);
	g_hash_table_iter_init(&it, self->seen);
	while (g_hash_table_iter_next(&it, &key, &value))
		g_hash_table_insert(copy->seen, g_strdup(key), value);
	return copy;
}

/**
 * lattice_chess_position_to_fen:
 * @self: a #LatticeChessPosition
 *
 * Returns: (transfer full): the position as a six-field FEN string
 */
gchar *
lattice_chess_position_to_fen(
	LatticeChessPosition *self
){
	g_autofree gchar *head = NULL;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);

	head = fen_fields(&self->pos);
	return g_strdup_printf("%s %u %u", head, self->pos.halfmove, self->pos.fullmove);
}

/**
 * lattice_chess_position_get_piece:
 * @self: a #LatticeChessPosition
 * @square: 0 (a1) to 63 (h8)
 *
 * Returns: the FEN letter of the piece on @square ("PNBRQK" white,
 *   "pnbrqk" black), or 0 when it is empty or off the board
 */
gchar
lattice_chess_position_get_piece(
	LatticeChessPosition *self,
	guint                 square
){
	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), '\0');

	return square < 64 ? self->pos.board[square] : '\0';
}

/**
 * lattice_chess_position_get_side_to_move:
 * @self: a #LatticeChessPosition
 *
 * Returns: whose move it is
 */
LatticeChessColor
lattice_chess_position_get_side_to_move(
	LatticeChessPosition *self
){
	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), LATTICE_CHESS_COLOR_WHITE);

	return self->pos.white ? LATTICE_CHESS_COLOR_WHITE : LATTICE_CHESS_COLOR_BLACK;
}

/**
 * lattice_chess_position_get_fullmove_number:
 * @self: a #LatticeChessPosition
 *
 * Returns: the move number (1 at the start, +1 after each black move)
 */
guint
lattice_chess_position_get_fullmove_number(
	LatticeChessPosition *self
){
	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), 1);

	return self->pos.fullmove;
}

/**
 * lattice_chess_position_in_check:
 * @self: a #LatticeChessPosition
 *
 * Returns: whether the side to move is in check
 */
gboolean
lattice_chess_position_in_check(
	LatticeChessPosition *self
){
	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), FALSE);

	return side_in_check(&self->pos, self->pos.white);
}

/*
 * insufficient_material:
 *
 * Neither side can mate: only kings, a single minor piece, or any
 * number of bishops that all stand on squares of one colour.
 */
static gboolean
insufficient_material(
	const Pos *p
){
	gint sq;
	gint minors;
	gint knights;
	gint bishop_colors;

	minors = 0;
	knights = 0;
	bishop_colors = 0;
	for (sq = 0; sq < 64; sq++)
	{
		switch (p->board[sq])
		{
		case '\0':
		case 'K':
		case 'k':
			break;
		case 'N':
		case 'n':
			knights++;
			minors++;
			break;
		case 'B':
		case 'b':
			minors++;
			bishop_colors |= ((FILE_OF(sq) + RANK_OF(sq)) % 2 == 0) ? 1 : 2;
			break;
		default:
			return FALSE;
		}
	}
	if (minors <= 1)
		return TRUE;
	return knights == 0 && bishop_colors != 3;
}

/**
 * lattice_chess_position_get_status:
 * @self: a #LatticeChessPosition
 *
 * Checkmate and stalemate first, then the draws lattice applies by
 * itself: insufficient material, threefold repetition, fifty moves.
 *
 * Returns: where the position stands
 */
LatticeChessStatus
lattice_chess_position_get_status(
	LatticeChessPosition *self
){
	g_autoptr(GArray) legal = NULL;
	g_autofree gchar *key = NULL;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), LATTICE_CHESS_STATUS_PLAYING);

	legal = gen_legal(&self->pos);
	if (legal->len == 0)
		return side_in_check(&self->pos, self->pos.white)
		       ? LATTICE_CHESS_STATUS_CHECKMATE : LATTICE_CHESS_STATUS_STALEMATE;
	if (insufficient_material(&self->pos))
		return LATTICE_CHESS_STATUS_DRAW_MATERIAL;
	key = fen_fields(&self->pos);
	if (GPOINTER_TO_UINT(g_hash_table_lookup(self->seen, key)) >= 3)
		return LATTICE_CHESS_STATUS_DRAW_REPETITION;
	if (self->pos.halfmove >= 100)
		return LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES;
	return LATTICE_CHESS_STATUS_PLAYING;
}

/* Converts the moves in @legal that start on @from (or all, for -1). */
static gchar **
moves_to_strv(
	GArray *legal,
	gint    from
){
	GPtrArray *out;
	guint i;

	out = g_ptr_array_new();
	for (i = 0; i < legal->len; i++)
	{
		const Move *m;

		m = &g_array_index(legal, Move, i);
		if (from < 0 || m->from == from)
			g_ptr_array_add(out, move_to_uci(m));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/**
 * lattice_chess_position_list_moves:
 * @self: a #LatticeChessPosition
 *
 * Returns: (transfer full) (array zero-terminated=1): every legal move
 *   in UCI, empty when the game is over by mate or stalemate
 */
gchar **
lattice_chess_position_list_moves(
	LatticeChessPosition *self
){
	g_autoptr(GArray) legal = NULL;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);

	legal = gen_legal(&self->pos);
	return moves_to_strv(legal, -1);
}

/**
 * lattice_chess_position_list_moves_from:
 * @self: a #LatticeChessPosition
 * @square: the square a piece would move from
 *
 * The legal moves of the piece on @square, for highlighting targets.
 *
 * Returns: (transfer full) (array zero-terminated=1): UCI moves
 */
gchar **
lattice_chess_position_list_moves_from(
	LatticeChessPosition *self,
	guint                 square
){
	g_autoptr(GArray) legal = NULL;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);

	legal = gen_legal(&self->pos);
	return moves_to_strv(legal, square < 64 ? (gint)square : 64);
}

/**
 * lattice_chess_position_is_legal:
 * @self: a #LatticeChessPosition
 * @uci: (nullable): a move in UCI
 *
 * Returns: whether @uci is a legal move here
 */
gboolean
lattice_chess_position_is_legal(
	LatticeChessPosition *self,
	const gchar          *uci
){
	Move m;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), FALSE);

	return find_legal(&self->pos, uci, &m);
}

/**
 * lattice_chess_position_move_to_san:
 * @self: a #LatticeChessPosition
 * @uci: a legal move in UCI
 * @error: return location for a #GError, or %NULL
 *
 * The move in standard algebraic notation ("Nf3", "exd5", "O-O",
 * "e8=Q+", "Qh4#"), disambiguated as needed.  An illegal move fails
 * with %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the SAN
 */
gchar *
lattice_chess_position_move_to_san(
	LatticeChessPosition *self,
	const gchar          *uci,
	GError              **error
){
	g_autoptr(GArray) legal = NULL;
	g_autoptr(GArray) after = NULL;
	g_autofree gchar *dest = NULL;
	GString *san;
	Move m;
	Pos next;
	gchar piece;
	gboolean capture;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	if (!find_legal(&self->pos, uci, &m))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a legal move");
		return NULL;
	}

	piece = g_ascii_toupper(self->pos.board[m.from]);
	capture = self->pos.board[m.to] != '\0'
	          || (piece == 'P' && (gint)m.to == self->pos.ep && FILE_OF(m.from) != FILE_OF(m.to));
	dest = lattice_chess_square_name(m.to);
	san = g_string_new(NULL);

	if (piece == 'K' && ABS(FILE_OF(m.to) - FILE_OF(m.from)) == 2)
		g_string_append(san, FILE_OF(m.to) == 6 ? "O-O" : "O-O-O");
	else if (piece == 'P')
	{
		if (capture)
			g_string_append_printf(san, "%cx", 'a' + FILE_OF(m.from));
		g_string_append(san, dest);
		if (m.promo != '\0')
			g_string_append_printf(san, "=%c", g_ascii_toupper(m.promo));
	}
	else
	{
		gboolean ambiguous;
		gboolean same_file;
		gboolean same_rank;

		/* another piece of the same kind that can reach the same square */
		ambiguous = FALSE;
		same_file = FALSE;
		same_rank = FALSE;
		legal = gen_legal(&self->pos);
		for (i = 0; i < legal->len; i++)
		{
			const Move *o;

			o = &g_array_index(legal, Move, i);
			if (o->to != m.to || o->from == m.from
			    || g_ascii_toupper(self->pos.board[o->from]) != piece)
				continue;
			ambiguous = TRUE;
			if (FILE_OF(o->from) == FILE_OF(m.from))
				same_file = TRUE;
			if (RANK_OF(o->from) == RANK_OF(m.from))
				same_rank = TRUE;
		}
		g_string_append_c(san, piece);
		if (ambiguous)
		{
			if (!same_file)
				g_string_append_c(san, (gchar)('a' + FILE_OF(m.from)));
			else if (!same_rank)
				g_string_append_c(san, (gchar)('1' + RANK_OF(m.from)));
			else
			{
				g_string_append_c(san, (gchar)('a' + FILE_OF(m.from)));
				g_string_append_c(san, (gchar)('1' + RANK_OF(m.from)));
			}
		}
		if (capture)
			g_string_append_c(san, 'x');
		g_string_append(san, dest);
	}

	/* check or mate after the move */
	next = self->pos;
	make_move(&next, &m);
	if (side_in_check(&next, next.white))
	{
		after = gen_legal(&next);
		g_string_append_c(san, after->len == 0 ? '#' : '+');
	}
	return g_string_free(san, FALSE);
}

/**
 * lattice_chess_position_play:
 * @self: a #LatticeChessPosition
 * @uci: a move in UCI
 * @error: return location for a #GError, or %NULL
 *
 * Plays @uci.  An illegal move, or any move once the game is over,
 * fails with %LATTICE_ERROR_INVALID and leaves the position unchanged.
 *
 * Returns: %TRUE when the move was played
 */
gboolean
lattice_chess_position_play(
	LatticeChessPosition *self,
	const gchar          *uci,
	GError              **error
){
	Move m;

	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (lattice_chess_position_get_status(self) != LATTICE_CHESS_STATUS_PLAYING)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The game is over");
		return FALSE;
	}
	if (!find_legal(&self->pos, uci, &m))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a legal move");
		return FALSE;
	}
	make_move(&self->pos, &m);
	g_free(self->last_move);
	self->last_move = move_to_uci(&m);
	note_position(self);
	return TRUE;
}

/**
 * lattice_chess_position_get_last_move:
 * @self: a #LatticeChessPosition
 *
 * Returns: (nullable): the UCI of the move that led here, for
 *   highlighting, or %NULL at the start
 */
const gchar *
lattice_chess_position_get_last_move(
	LatticeChessPosition *self
){
	g_return_val_if_fail(LATTICE_IS_CHESS_POSITION(self), NULL);

	return self->last_move;
}

/**
 * lattice_chess_square_from_name:
 * @name: a square name such as "e4" (lowercase file)
 * @out_square: (out): the square number
 *
 * Returns: whether @name is a square
 */
gboolean
lattice_chess_square_from_name(
	const gchar *name,
	guint       *out_square
){
	g_return_val_if_fail(out_square != NULL, FALSE);

	if (name == NULL || name[0] < 'a' || name[0] > 'h' || name[1] < '1' || name[1] > '8' || name[2] != '\0')
		return FALSE;
	*out_square = (guint)((name[1] - '1') * 8 + (name[0] - 'a'));
	return TRUE;
}

/**
 * lattice_chess_square_name:
 * @square: 0 (a1) to 63 (h8)
 *
 * Returns: (transfer full): the square's name, "??" off the board
 */
gchar *
lattice_chess_square_name(
	guint square
){
	if (square >= 64)
		return g_strdup("??");
	return g_strdup_printf("%c%c", 'a' + (gint)(square % 8), '1' + (gint)(square / 8));
}

/**
 * lattice_chess_piece_symbol:
 * @piece: a FEN piece letter
 *
 * Returns: the Unicode chess symbol for @piece ("♔" for 'K', "♟" for
 *   'p'), or "" for anything else
 */
const gchar *
lattice_chess_piece_symbol(
	gchar piece
){
	switch (piece)
	{
	case 'K': return "♔";
	case 'Q': return "♕";
	case 'R': return "♖";
	case 'B': return "♗";
	case 'N': return "♘";
	case 'P': return "♙";
	case 'k': return "♚";
	case 'q': return "♛";
	case 'r': return "♜";
	case 'b': return "♝";
	case 'n': return "♞";
	case 'p': return "♟";
	default:  return "";
	}
}
