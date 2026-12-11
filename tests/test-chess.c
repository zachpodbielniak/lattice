/* test-chess.c - the chess rules engine
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Move generation is checked by perft (the number of move sequences of
 * a given length) against the published counts for the start position,
 * "Kiwipete" (castling, pins, promotions) and "position 3" (en passant
 * and discovered checks); then SAN, the endings, and hostile FEN.
 */

#include <lattice.h>

#include <string.h>

/* ── Perft ───────────────────────────────────────────────────────────── */

static guint64
perft(
	LatticeChessPosition *pos,
	guint                 depth
){
	g_auto(GStrv) moves = NULL;
	guint64 nodes;
	guint i;

	moves = lattice_chess_position_list_moves(pos);
	if (depth == 1)
		return g_strv_length(moves);
	nodes = 0;
	for (i = 0; moves[i] != NULL; i++)
	{
		g_autoptr(LatticeChessPosition) next = lattice_chess_position_copy(pos);

		/* repetition draws would stop play(); perft ignores them, so
		 * only positions that are still being played are counted on */
		g_assert_true(lattice_chess_position_play(next, moves[i], NULL)
		              || lattice_chess_position_get_status(next) != LATTICE_CHESS_STATUS_PLAYING);
		nodes += perft(next, depth - 1);
	}
	return nodes;
}

static void
check_perft(
	const gchar *fen,
	guint        depth,
	guint64      expected
){
	g_autoptr(LatticeChessPosition) pos = NULL;
	g_autoptr(GError) error = NULL;

	pos = lattice_chess_position_new_from_fen(fen, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(perft(pos, depth), ==, expected);
}

static void
test_perft_start(void)
{
	const gchar *start = "rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1";

	check_perft(start, 1, 20);
	check_perft(start, 2, 400);
	check_perft(start, 3, 8902);
}

static void
test_perft_kiwipete(void)
{
	const gchar *kiwi = "r3k2r/p1ppqpb1/bn2pnp1/3PN3/1p2P3/2N2Q1p/PPPBBPPP/R3K2R w KQkq - 0 1";

	check_perft(kiwi, 1, 48);
	check_perft(kiwi, 2, 2039);
}

static void
test_perft_position3(void)
{
	const gchar *p3 = "8/2p5/3p4/KP5r/1R3p1k/8/4P1P1/8 w - - 0 1";

	check_perft(p3, 1, 14);
	check_perft(p3, 2, 191);
	check_perft(p3, 3, 2812);
}

static void
test_perft_promotions(void)
{
	/* "position 4": promotions, castling through check */
	check_perft("r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1", 1, 6);
	check_perft("r3k2r/Pppp1ppp/1b3nbN/nP6/BBP1P3/q4N2/Pp1P2PP/R2Q1RK1 w kq - 0 1", 2, 264);
}

/* ── SAN and play ────────────────────────────────────────────────────── */

static gchar *
san_of(
	const gchar *fen,
	const gchar *uci
){
	g_autoptr(LatticeChessPosition) pos = NULL;

	pos = fen != NULL ? lattice_chess_position_new_from_fen(fen, NULL) : lattice_chess_position_new();
	g_assert_nonnull(pos);
	return lattice_chess_position_move_to_san(pos, uci, NULL);
}

static void
test_san(void)
{
	g_autofree gchar *e4 = san_of(NULL, "e2e4");
	g_autofree gchar *nf3 = san_of(NULL, "g1f3");
	g_autofree gchar *castle = san_of("r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1", "e1g1");
	g_autofree gchar *long_castle = san_of("r3k2r/8/8/8/8/8/8/R3K2R w KQkq - 0 1", "e1c1");
	g_autofree gchar *promo = san_of("8/4P3/8/8/8/8/k7/4K3 w - - 0 1", "e7e8q");
	g_autofree gchar *under = san_of("8/4P3/8/8/8/8/k7/4K3 w - - 0 1", "e7e8n");
	g_autofree gchar *file_dis = san_of("4k3/8/8/8/8/8/4K3/R6R w - - 0 1", "a1d1");
	g_autofree gchar *rank_dis = san_of("4k3/8/8/R7/8/8/8/R3K3 w - - 0 1", "a1a3");
	g_autofree gchar *mate = san_of("rnbqkbnr/pppp1ppp/8/4p3/6P1/5P2/PPPPP2P/RNBQKBNR b KQkq g3 0 2", "d8h4");
	g_autofree gchar *ep = san_of("4k3/8/8/3pP3/8/8/8/4K3 w - d6 0 1", "e5d6");
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeChessPosition) pos = lattice_chess_position_new();

	g_assert_cmpstr(e4, ==, "e4");
	g_assert_cmpstr(nf3, ==, "Nf3");
	g_assert_cmpstr(castle, ==, "O-O");
	g_assert_cmpstr(long_castle, ==, "O-O-O");
	g_assert_cmpstr(promo, ==, "e8=Q");
	g_assert_cmpstr(under, ==, "e8=N");
	g_assert_cmpstr(file_dis, ==, "Rad1");
	g_assert_cmpstr(rank_dis, ==, "R1a3");
	g_assert_cmpstr(mate, ==, "Qh4#");
	g_assert_cmpstr(ep, ==, "exd6");

	g_assert_null(lattice_chess_position_move_to_san(pos, "e2e5", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

static void
test_play_and_fen(void)
{
	g_autoptr(LatticeChessPosition) pos = lattice_chess_position_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *fen = NULL;
	g_auto(GStrv) from_g1 = NULL;

	g_assert_cmpint(lattice_chess_position_get_side_to_move(pos), ==, LATTICE_CHESS_COLOR_WHITE);
	g_assert_null(lattice_chess_position_get_last_move(pos));
	g_assert_true(lattice_chess_position_play(pos, "e2e4", &error));
	g_assert_no_error(error);
	g_assert_cmpstr(lattice_chess_position_get_last_move(pos), ==, "e2e4");
	g_assert_cmpint(lattice_chess_position_get_piece(pos, 28), ==, 'P');
	g_assert_cmpint(lattice_chess_position_get_piece(pos, 12), ==, '\0');
	g_assert_cmpint(lattice_chess_position_get_piece(pos, 99), ==, '\0');
	fen = lattice_chess_position_to_fen(pos);
	/* no black pawn can take en passant: the square is not written */
	g_assert_cmpstr(fen, ==, "rnbqkbnr/pppppppp/8/8/4P3/8/PPPP1PPP/RNBQKBNR b KQkq - 0 1");

	/* illegal, malformed, wrong side */
	g_assert_false(lattice_chess_position_play(pos, "e4e5", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_chess_position_play(pos, "e7e9", NULL));
	g_assert_false(lattice_chess_position_play(pos, "", NULL));
	g_assert_false(lattice_chess_position_play(pos, NULL, NULL));
	g_assert_false(lattice_chess_position_play(pos, "e7e5qq", NULL));
	g_assert_false(lattice_chess_position_is_legal(pos, "E7E5"));

	from_g1 = lattice_chess_position_list_moves_from(pos, 62);
	g_assert_cmpuint(g_strv_length(from_g1), ==, 2);

	{
		guint sq;
		g_autofree gchar *name = lattice_chess_square_name(63);

		g_assert_cmpstr(name, ==, "h8");
		g_assert_true(lattice_chess_square_from_name("a1", &sq));
		g_assert_cmpuint(sq, ==, 0);
		g_assert_false(lattice_chess_square_from_name("i1", &sq));
		g_assert_false(lattice_chess_square_from_name("a9", &sq));
		g_assert_false(lattice_chess_square_from_name("a10", &sq));
		g_assert_false(lattice_chess_square_from_name(NULL, &sq));
		g_assert_cmpstr(lattice_chess_piece_symbol('K'), ==, "♔");
		g_assert_cmpstr(lattice_chess_piece_symbol('x'), ==, "");
	}
}

static void
test_promotion_needs_piece(void)
{
	g_autoptr(LatticeChessPosition) pos = NULL;

	pos = lattice_chess_position_new_from_fen("8/4P3/8/8/8/8/k7/4K3 w - - 0 1", NULL);
	g_assert_false(lattice_chess_position_is_legal(pos, "e7e8"));
	g_assert_false(lattice_chess_position_is_legal(pos, "e7e8k"));
	g_assert_true(lattice_chess_position_play(pos, "e7e8r", NULL));
	g_assert_cmpint(lattice_chess_position_get_piece(pos, 60), ==, 'R');
}

/* ── Endings ─────────────────────────────────────────────────────────── */

static void
play_all(
	LatticeChessPosition *pos,
	const gchar * const  *moves
){
	guint i;

	for (i = 0; moves[i] != NULL; i++)
		g_assert_true(lattice_chess_position_play(pos, moves[i], NULL));
}

static void
test_endings(void)
{
	static const gchar * const fools[] = { "f2f3", "e7e5", "g2g4", "d8h4", NULL };
	static const gchar * const shuffle[] = {
		"g1f3", "g8f6", "f3g1", "f6g8", "g1f3", "g8f6", "f3g1", "f6g8", NULL
	};
	g_autoptr(LatticeChessPosition) mate = lattice_chess_position_new();
	g_autoptr(LatticeChessPosition) stale = NULL;
	g_autoptr(LatticeChessPosition) bare = NULL;
	g_autoptr(LatticeChessPosition) bishops = NULL;
	g_autoptr(LatticeChessPosition) knights = NULL;
	g_autoptr(LatticeChessPosition) rep = lattice_chess_position_new();
	g_autoptr(LatticeChessPosition) fifty = NULL;
	g_auto(GStrv) none = NULL;

	play_all(mate, fools);
	g_assert_true(lattice_chess_position_in_check(mate));
	g_assert_cmpint(lattice_chess_position_get_status(mate), ==, LATTICE_CHESS_STATUS_CHECKMATE);
	none = lattice_chess_position_list_moves(mate);
	g_assert_cmpuint(g_strv_length(none), ==, 0);
	g_assert_false(lattice_chess_position_play(mate, "a2a3", NULL));

	stale = lattice_chess_position_new_from_fen("7k/5Q2/6K1/8/8/8/8/8 b - - 0 1", NULL);
	g_assert_nonnull(stale);
	g_assert_cmpint(lattice_chess_position_get_status(stale), ==, LATTICE_CHESS_STATUS_STALEMATE);

	bare = lattice_chess_position_new_from_fen("8/8/8/4k3/8/8/8/4K2N w - - 0 1", NULL);
	g_assert_nonnull(bare);
	g_assert_cmpint(lattice_chess_position_get_status(bare), ==, LATTICE_CHESS_STATUS_DRAW_MATERIAL);
	/* bishops on one colour cannot mate; on both colours they can */
	bishops = lattice_chess_position_new_from_fen("4kb2/8/8/8/8/8/8/2B1K3 w - - 0 1", NULL);
	g_assert_nonnull(bishops);
	g_assert_cmpint(lattice_chess_position_get_status(bishops), ==, LATTICE_CHESS_STATUS_DRAW_MATERIAL);
	knights = lattice_chess_position_new_from_fen("8/8/8/4k3/8/8/2N5/1N2K3 w - - 0 1", NULL);
	g_assert_nonnull(knights);
	g_assert_cmpint(lattice_chess_position_get_status(knights), ==, LATTICE_CHESS_STATUS_PLAYING);

	play_all(rep, shuffle);
	g_assert_cmpint(lattice_chess_position_get_status(rep), ==, LATTICE_CHESS_STATUS_DRAW_REPETITION);

	fifty = lattice_chess_position_new_from_fen("4k3/8/8/8/8/8/8/R3K3 w - - 99 80", NULL);
	g_assert_nonnull(fifty);
	g_assert_cmpint(lattice_chess_position_get_status(fifty), ==, LATTICE_CHESS_STATUS_PLAYING);
	g_assert_true(lattice_chess_position_play(fifty, "a1a2", NULL));
	g_assert_cmpint(lattice_chess_position_get_status(fifty), ==, LATTICE_CHESS_STATUS_DRAW_FIFTY_MOVES);
}

static void
test_bad_fen(void)
{
	static const gchar * const bad[] = {
		"",
		"garbage",
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP w KQkq - 0 1",                 /* 7 ranks */
		"rnbqkbnr/pppppppp/8/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",      /* 9 ranks */
		"rnbqkbnr/pppppppp/9/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",        /* 9 files */
		"rnbqkbnr/ppppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 1",       /* 9 pieces */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR x KQkq - 0 1",        /* side */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkz - 0 1",        /* castling */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq e5 0 1",       /* ep rank */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - -1 1",       /* clock */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0 0",        /* move 0 */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq",              /* 3 fields */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w KQkq - 0",          /* 5 fields */
		"rnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKKNR w - - 0 1",           /* two kings */
		"rnbq1bnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w - - 0 1",           /* no black king */
		"Pnbqkbnr/pppppppp/8/8/8/8/PPPPPPPP/RNBQKBNR w - - 0 1",           /* pawn on rank 8 */
		"4k3/8/8/8/8/8/8/R3K2r w - - 0 1",                                 /* black to move gives... */
		"4k3/4R3/8/8/8/8/8/4K3 w - - 0 1",                                 /* side not to move in check */
		"4k3/8/8/8/8/8/8/4K3 w - - 0 1 extra",
		"4k3/8/8/8/8/8/8/4K3\tw - - 0 1",
		"4k3/8/8/8/8/8/8/4K3 w - - 0 1                                                                                                                              ",
		NULL
	};
	guint i;

	for (i = 0; bad[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticeChessPosition) pos = NULL;

		/* the rook-check entry is legal (white to move, black king
		 * safe): skip it rather than pretend */
		if (g_str_has_prefix(bad[i], "4k3/8/8/8/8/8/8/R3K2r"))
			continue;
		pos = lattice_chess_position_new_from_fen(bad[i], &error);
		if (pos != NULL)
			g_error("accepted bad FEN %u: %s", i, bad[i]);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	}
	g_assert_null(lattice_chess_position_new_from_fen(NULL, NULL));

	{
		g_autofree gchar *big = g_strnfill(LATTICE_CHESS_MAX_FEN + 10, '8');

		g_assert_null(lattice_chess_position_new_from_fen(big, NULL));
	}

	/* castling rights without the pieces are dropped, not trusted */
	{
		g_autoptr(LatticeChessPosition) pos = NULL;
		g_autofree gchar *fen = NULL;

		pos = lattice_chess_position_new_from_fen("4k3/8/8/8/8/8/8/4K3 w KQkq - 0 1", NULL);
		g_assert_nonnull(pos);
		fen = lattice_chess_position_to_fen(pos);
		g_assert_cmpstr(fen, ==, "4k3/8/8/8/8/8/8/4K3 w - - 0 1");
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/chess/perft/start", test_perft_start);
	g_test_add_func("/chess/perft/kiwipete", test_perft_kiwipete);
	g_test_add_func("/chess/perft/position3", test_perft_position3);
	g_test_add_func("/chess/perft/promotions", test_perft_promotions);
	g_test_add_func("/chess/san", test_san);
	g_test_add_func("/chess/play-and-fen", test_play_and_fen);
	g_test_add_func("/chess/promotion-needs-piece", test_promotion_needs_piece);
	g_test_add_func("/chess/endings", test_endings);
	g_test_add_func("/chess/bad-fen", test_bad_fen);

	return g_test_run();
}
