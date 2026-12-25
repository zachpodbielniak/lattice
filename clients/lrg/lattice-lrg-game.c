/* lattice-lrg-game.c - games: the card in the room, and the page they are played on
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeGame has the rules, the protocol and whose turn it is; what may be
 * done is asked of it, never decided here.  A row in the room shows how the
 * game stands and answers an invitation; a click opens it on a page, where
 * it is played with the mouse or the keys.
 *
 * Names are the members' of the room; nothing a game event says is drawn
 * but what the library made of it.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <string.h>

#define SMALL     (232.0f)     /* a board in a row */
#define CARD_W    (40.0f)
#define CARD_H    (56.0f)
#define SEAT      (66.0f)
#define SEAS      (328.0f)     /* each of two beside each other */
#define SLIDE     (0.28)       /* seconds a piece is on its way */

typedef struct
{
	LatticeGame *game;
	gchar       *room_id;
	gulong       changed_id;
	gint         selected;     /* a chess piece that is picked up, or -1 */
	gint         cursor;       /* the keys' place on the board, or -1 */
	gchar       *fleet;        /* a layout that is looked at, not placed yet */
	guint        amount;       /* what to bet */
	guint        n_actions;    /* when it was drawn: more of them, something moved */
	gdouble      moved_at;
	gboolean     below;        /* the keys are in the rows under the board */
	gfloat       board;        /* the side of the board the page was filled for */
} Play;

/* The members' name for a player; "You" for the user. */
static const gchar *
name_of(
	LatticeLrgBackend *self,
	LatticeGame       *game,
	const gchar       *room_id,
	gint               seat
){
	const gchar *id = seat >= 0 ? lattice_game_get_player(game, (guint)seat) : NULL;
	GListModel *members = room_id != NULL ? lattice_app_get_members(self->app, room_id) : NULL;
	guint i;

	if (seat >= 0 && seat == lattice_game_get_own_seat(game))
		return "You";
	for (i = 0; id != NULL && members != NULL && i < g_list_model_get_n_items(members); i++)
	{
		g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

		/* the list keeps it */
		if (g_strcmp0(lattice_member_get_user_id(m), id) == 0)
			return lattice_member_get_display_name(m);
	}
	return id != NULL ? id : "?";
}

/* "Chess: You vs Alice" */
static gchar *
title_of(
	LatticeLrgBackend *self,
	LatticeGame       *game,
	const gchar       *room_id
){
	GString *t = g_string_new(lattice_game_kind_get_title(lattice_game_get_kind(game)));
	guint n = lattice_game_get_n_players(game);
	guint i;

	for (i = 0; i < n; i++)
		g_string_append_printf(t, "%s%s", i == 0 ? ": " : n == 2 ? " vs " : ", ", name_of(self, game, room_id, (gint)i));
	return g_string_free(t, FALSE);
}

static gboolean
is_table(
	LatticeGame *game
){
	return lattice_game_get_kind(game) == LATTICE_GAME_KIND_BLACKJACK || lattice_game_get_kind(game) == LATTICE_GAME_KIND_POKER;
}

static gboolean
has_board(
	LatticeGame *game
){
	return lattice_game_get_status(game) == LATTICE_GAME_STATUS_PLAYING || lattice_game_get_status(game) == LATTICE_GAME_STATUS_FINISHED;
}

/* ── chess ────────────────────────────────────────────────────────────── */

static const gchar *
piece_sign(
	gchar piece
){
	/* the solid ones for both sides: the colour says whose */
	return lattice_chess_piece_symbol(g_ascii_tolower(piece));
}

static void
paint_piece(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gchar              piece,
	gfloat             x,
	gfloat             y,
	gfloat             cell
){
	gboolean white = g_ascii_isupper(piece);
	GrlColor ink = lattice_lrg_color(white ? (LatticeLrgRgb){ 250, 250, 250 } : (LatticeLrgRgb){ 20, 20, 28 }, 1.0);
	GrlColor edge = lattice_lrg_color(white ? (LatticeLrgRgb){ 20, 20, 28 } : (LatticeLrgRgb){ 235, 235, 245 }, white ? 0.55 : 0.35);
	const gchar *sign = piece_sign(piece);
	gfloat size = cell * 0.74f;
	gfloat w = lattice_lrg_label_width(self, sign, size, LRG_FACE_REGULAR);
	gfloat px = x + (cell - w) * 0.5f;
	gfloat py = y + (cell - size * 1.3f) * 0.5f;

	lattice_lrg_paint_label(self, list, sign, px + 1.2f, py + 1.2f, 0.0f, size, LRG_FACE_REGULAR, &edge);
	lattice_lrg_paint_label(self, list, sign, px, py, 0.0f, size, LRG_FACE_REGULAR, &ink);
}

static gboolean
last_squares(
	LatticeChessPosition *position,
	guint                *from,
	guint                *to
){
	const gchar *last = lattice_chess_position_get_last_move(position);
	gchar a[3] = { 0 };
	gchar b[3] = { 0 };

	if (last == NULL || strlen(last) < 4)
		return FALSE;
	memcpy(a, last, 2);
	memcpy(b, last + 2, 2);
	return lattice_chess_square_from_name(a, from) && lattice_chess_square_from_name(b, to);
}

/* The board @size wide; with @view its squares are buttons, @play what is picked up. */
static void
paint_chess(
	LatticeLrgBackend *self,
	LatticeLrgView    *view,
	LrgPaintList      *list,
	LatticeGame       *game,
	Play              *play,
	gfloat             x,
	gfloat             y,
	gfloat             size
){
	const LatticeLrgPalette *p = &self->palette;
	LatticeChessPosition *position = lattice_game_chess_get_position(game);
	gboolean flip = lattice_game_get_own_seat(game) == 1;
	GrlColor light = lattice_lrg_color(lattice_lrg_mix(p->accent, (LatticeLrgRgb){ 255, 255, 255 }, 0.62), 0.92);
	GrlColor dark = lattice_lrg_color(lattice_lrg_mix(p->accent, p->background[0], 0.45), 0.92);
	GrlColor hot = lattice_lrg_color(p->highlight, 0.45);
	GrlColor bad = lattice_lrg_color(p->error, 0.65);
	GrlColor mark = lattice_lrg_color(p->highlight, 1.0);
	g_auto(GStrv) targets = NULL;
	gfloat cell = size / 8.0f;
	gdouble slide = play != NULL && self->effects.animations ? CLAMP((self->clock - play->moved_at) / SLIDE, 0.0, 1.0) : 1.0;
	guint from = 64;
	guint to = 64;
	gboolean last;
	gboolean check;
	gchar king;
	guint row;
	guint col;

	if (position == NULL)
		return;
	last = last_squares(position, &from, &to);
	check = lattice_chess_position_in_check(position);
	king = lattice_chess_position_get_side_to_move(position) == LATTICE_CHESS_COLOR_WHITE ? 'K' : 'k';
	if (play != NULL && play->selected >= 0)
		targets = lattice_chess_position_list_moves_from(position, (guint)play->selected);
	for (row = 0; row < 8; row++)
		for (col = 0; col < 8; col++)
		{
			guint sq = lattice_lrg_chess_square(flip, row, col);
			gchar piece = lattice_chess_position_get_piece(position, sq);
			gfloat cx = x + (gfloat)col * cell;
			gfloat cy = y + (gfloat)row * cell;
			gboolean over = view != NULL && lattice_lrg_view_hit(view, cx, cy, cell, cell, LATTICE_LRG_FORM_HIT + (gint)sq, NULL);
			guint i;

			lrg_paint_list_rect(list, cx, cy, cell, cell, 0.0f, ((sq % 8) + (sq / 8)) % 2 == 1 ? &light : &dark);
			if (last && (sq == from || sq == to))
				lrg_paint_list_rect(list, cx, cy, cell, cell, 0.0f, &hot);
			if (check && piece == king)
				lrg_paint_list_rect(list, cx, cy, cell, cell, 0.0f, &bad);
			if (play != NULL && (play->selected == (gint)sq || play->cursor == (gint)sq || over))
				lrg_paint_list_border(list, cx + 1.0f, cy + 1.0f, cell - 2.0f, cell - 2.0f, 3.0f, play->selected == (gint)sq ? 3.0f : 1.5f, &mark);
			for (i = 0; targets != NULL && targets[i] != NULL; i++)
			{
				gchar name[3] = { targets[i][2], targets[i][3], '\0' };
				guint t;

				if (!lattice_chess_square_from_name(name, &t) || t != sq)
					continue;
				if (piece != '\0')
					lrg_paint_list_border(list, cx + 3.0f, cy + 3.0f, cell - 6.0f, cell - 6.0f, cell * 0.5f, 3.0f, &mark);
				else
					lrg_paint_list_circle(list, cx + cell * 0.5f, cy + cell * 0.5f, cell * 0.14f, &mark);
				break;
			}
		}
	/* the pieces over all squares: the one that moved may still be on its way */
	for (row = 0; row < 8; row++)
		for (col = 0; col < 8; col++)
		{
			guint sq = lattice_lrg_chess_square(flip, row, col);
			gchar piece = lattice_chess_position_get_piece(position, sq);
			gfloat cx = x + (gfloat)col * cell;
			gfloat cy = y + (gfloat)row * cell;

			if (piece == '\0')
				continue;
			if (last && sq == to && slide < 1.0)
			{
				guint r;
				guint c;
				gfloat ease = (gfloat)(1.0 - pow(1.0 - slide, 3.0));

				lattice_lrg_chess_place(flip, from, &r, &c);
				cx = x + (gfloat)c * cell + (cx - x - (gfloat)c * cell) * ease;
				cy = y + (gfloat)r * cell + (cy - y - (gfloat)r * cell) * ease;
				lattice_lrg_wake(self);
			}
			paint_piece(self, list, piece, cx, cy, cell);
		}
}

/* "1. e4 e5  2. Nf3", the newest last. */
static gchar *
chess_moves(
	LatticeGame *game
){
	g_auto(GStrv) moves = lattice_game_chess_dup_moves(game);
	GString *text = g_string_new(NULL);
	guint i;

	for (i = 0; moves != NULL && moves[i] != NULL; i++)
	{
		if (i % 2 == 0)
			g_string_append_printf(text, "%s%u. ", i == 0 ? "" : "  ", i / 2 + 1);
		else
			g_string_append_c(text, ' ');
		g_string_append(text, moves[i]);
	}
	return g_string_free(text, FALSE);
}

/* ── Battleship ───────────────────────────────────────────────────────── */

static void
paint_sea(
	LatticeLrgBackend *self,
	LatticeLrgView    *view,
	LrgPaintList      *list,
	LatticeGame       *game,
	Play              *play,
	guint              seat,
	const gchar       *fleet,
	gfloat             x,
	gfloat             y,
	gfloat             size
){
	const LatticeLrgPalette *p = &self->palette;
	gfloat cell = size / (gfloat)LATTICE_BATTLESHIP_SIZE;
	GrlColor deep = lattice_lrg_color(lattice_lrg_mix(p->background[0], (LatticeLrgRgb){ 16, 74, 128 }, 0.75), 0.92);
	GrlColor line = lattice_lrg_color(p->text, 0.10);
	GrlColor ship = lattice_lrg_color(lattice_lrg_mix(p->dim, p->text, 0.3), 0.95);
	GrlColor hit = lattice_lrg_color(p->error, 1.0);
	GrlColor sunk = lattice_lrg_color(p->error, 0.45);
	GrlColor miss = lattice_lrg_color(p->text, 0.65);
	GrlColor mark = lattice_lrg_color(p->highlight, 1.0);
	guint i;

	lrg_paint_list_rect(list, x, y, size, size, 8.0f, &deep);
	for (i = 0; i < LATTICE_BATTLESHIP_SIZE * LATTICE_BATTLESHIP_SIZE; i++)
	{
		gfloat cx = x + (gfloat)(i % LATTICE_BATTLESHIP_SIZE) * cell;
		gfloat cy = y + (gfloat)(i / LATTICE_BATTLESHIP_SIZE) * cell;
		LatticeBattleshipCell shown = fleet != NULL
		                              ? (lattice_battleship_layout_ship_at(fleet, i) >= 0 ? LATTICE_BATTLESHIP_CELL_SHIP
		                                 : LATTICE_BATTLESHIP_CELL_EMPTY)
		                              : lattice_game_battleship_get_cell(game, seat, i);
		gfloat m = cell * 0.5f;

		lrg_paint_list_border(list, cx, cy, cell, cell, 0.0f, 0.5f, &line);
		switch (shown)
		{
		case LATTICE_BATTLESHIP_CELL_SHIP:
			lrg_paint_list_rect(list, cx + 1.5f, cy + 1.5f, cell - 3.0f, cell - 3.0f, 3.0f, &ship);
			break;
		case LATTICE_BATTLESHIP_CELL_MISS:
			lrg_paint_list_circle(list, cx + m, cy + m, cell * 0.14f, &miss);
			break;
		case LATTICE_BATTLESHIP_CELL_SUNK:
			lrg_paint_list_rect(list, cx + 0.5f, cy + 0.5f, cell - 1.0f, cell - 1.0f, 3.0f, &sunk);
			/* fall through */
		case LATTICE_BATTLESHIP_CELL_HIT:
			if (shown == LATTICE_BATTLESHIP_CELL_HIT && self->effects.bloom)
				lrg_paint_list_shadow(list, cx + m * 0.5f, cy + m * 0.5f, m, m, m * 0.5f, cell * 0.4f, 0.0f, 0.0f, 0.0f, &sunk);
			lrg_paint_list_line(list, cx + cell * 0.25f, cy + cell * 0.25f, cx + cell * 0.75f, cy + cell * 0.75f, 2.4f, &hit);
			lrg_paint_list_line(list, cx + cell * 0.75f, cy + cell * 0.25f, cx + cell * 0.25f, cy + cell * 0.75f, 2.4f, &hit);
			break;
		case LATTICE_BATTLESHIP_CELL_PENDING:
			lrg_paint_list_border(list, cx + m * 0.5f, cy + m * 0.5f, m, m, m * 0.5f, 2.0f, &mark);
			break;
		case LATTICE_BATTLESHIP_CELL_EMPTY:
		default:
			break;
		}
		if (view != NULL && play != NULL)
		{
			gboolean over = shown == LATTICE_BATTLESHIP_CELL_EMPTY &&
			                lattice_lrg_view_hit(view, cx, cy, cell, cell, LATTICE_LRG_FORM_HIT + (gint)i, NULL);

			if (over || play->cursor == (gint)i)
				lrg_paint_list_border(list, cx + 1.0f, cy + 1.0f, cell - 2.0f, cell - 2.0f, 3.0f, 2.0f, &mark);
		}
	}
}

/* ── cards ────────────────────────────────────────────────────────────── */

static void
paint_playing_card(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gint               card,
	gfloat             x,
	gfloat             y
){
	const LatticeLrgPalette *p = &self->palette;
	GrlColor face = lattice_lrg_color((LatticeLrgRgb){ 248, 248, 250 }, 1.0);
	GrlColor back = lattice_lrg_color(p->accent, 1.0);
	GrlColor weave = lattice_lrg_color(p->on_accent, 0.35);
	GrlColor edge = lattice_lrg_color((LatticeLrgRgb){ 0, 0, 0 }, 0.35);
	GrlColor ink = lattice_lrg_color(card >= 0 && lattice_card_is_red(card) ? (LatticeLrgRgb){ 200, 30, 50 } : (LatticeLrgRgb){ 25, 25, 35 },
	                                 1.0);

	if (self->effects.bloom)
		lrg_paint_list_shadow(list, x, y, CARD_W, CARD_H, 6.0f, 6.0f, 0.0f, 1.0f, 2.0f, &edge);
	if (card == LATTICE_CARD_NONE)
	{
		lrg_paint_list_rect(list, x, y, CARD_W, CARD_H, 6.0f, &back);
		lrg_paint_list_border(list, x + 4.0f, y + 4.0f, CARD_W - 8.0f, CARD_H - 8.0f, 4.0f, 1.5f, &weave);
		lrg_paint_list_line(list, x + 8.0f, y + 10.0f, x + CARD_W - 8.0f, y + CARD_H - 10.0f, 1.5f, &weave);
		lrg_paint_list_line(list, x + CARD_W - 8.0f, y + 10.0f, x + 8.0f, y + CARD_H - 10.0f, 1.5f, &weave);
		return;
	}
	{
		g_autofree gchar *name = lattice_card_name(card);
		gfloat w = lattice_lrg_label_width(self, name, 17.0f, LRG_FACE_BOLD);

		lrg_paint_list_rect(list, x, y, CARD_W, CARD_H, 6.0f, &face);
		lattice_lrg_paint_label(self, list, name, x + (CARD_W - w) * 0.5f, y + CARD_H * 0.5f - 12.0f, 0.0f, 17.0f, LRG_FACE_BOLD, &ink);
	}
}

static gfloat
table_height(
	LatticeGame *game
){
	return CARD_H + 24.0f + (gfloat)lattice_game_get_n_players(game) * SEAT;
}

static void
paint_table(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	LatticeGame       *game,
	const gchar       *room_id,
	gfloat             x,
	gfloat             y,
	gfloat             width
){
	const LatticeLrgPalette *p = &self->palette;
	gboolean blackjack = lattice_game_get_kind(game) == LATTICE_GAME_KIND_BLACKJACK;
	GrlColor felt = lattice_lrg_color(lattice_lrg_mix(p->background[0], (LatticeLrgRgb){ 14, 84, 54 }, 0.8), 0.95);
	GrlColor fg = lattice_lrg_color((LatticeLrgRgb){ 245, 245, 245 }, 1.0);
	GrlColor dim = lattice_lrg_color((LatticeLrgRgb){ 245, 245, 245 }, 0.7);
	GrlColor bad = lattice_lrg_color(p->error, 1.0);
	GrlColor turn = lattice_lrg_color(p->highlight, 1.0);
	g_autofree gchar *pot = g_strdup_printf("%s %u", blackjack ? "Bets" : "Pot", lattice_game_cards_get_pot(game));
	guint n = lattice_game_cards_get_n_table_cards(game);
	guint seat;
	guint i;

	lrg_paint_list_rect(list, x, y, width, table_height(game), 16.0f, &felt);
	lattice_lrg_paint_label(self, list, blackjack ? "Dealer" : "Board", x + 14.0f, y + 32.0f, 70.0f, 14.0f, LRG_FACE_BOLD, &fg);
	for (i = 0; i < n; i++)
		paint_playing_card(self, list, lattice_game_cards_get_table_card(game, i), x + 88.0f + (gfloat)i * (CARD_W + 6.0f), y + 12.0f);
	lattice_lrg_paint_label(self, list, pot, x + width - 14.0f - lattice_lrg_label_width(self, pot, 14.0f, LRG_FACE_BOLD), y + 32.0f, 0.0f,
	                        14.0f, LRG_FACE_BOLD, &fg);
	y += CARD_H + 24.0f;
	for (seat = 0; seat < lattice_game_get_n_players(game); seat++, y += SEAT)
	{
		gboolean now = (gint)seat == lattice_game_get_turn(game);
		g_autofree gchar *note = lattice_game_cards_dup_seat_note(game, seat);
		g_autofree gchar *name = g_strdup_printf("%s%s", (gint)seat == lattice_game_cards_get_button(game) ? "\xe2\x97\x89 " : "",
		                                         name_of(self, game, room_id, (gint)seat));
		GString *money = g_string_new(NULL);
		gboolean cheat = lattice_game_cards_get_audit(game, seat) < 0;

		g_string_append_printf(money, "%u chips", lattice_game_cards_get_chips(game, seat));
		if (lattice_game_cards_get_bet(game, seat) > 0)
			g_string_append_printf(money, ", bet %u", lattice_game_cards_get_bet(game, seat));
		if (note != NULL)
			g_string_append_printf(money, " \xc2\xb7 %s", note);
		if (now)
			lrg_paint_list_border(list, x + 6.0f, y, width - 12.0f, SEAT - 4.0f, 10.0f, 1.8f, &turn);
		lattice_lrg_paint_label(self, list, name, x + 14.0f, y + 12.0f, 120.0f, 13.5f, LRG_FACE_BOLD, now ? &turn : &fg);
		n = lattice_game_cards_get_n_cards(game, seat);
		for (i = 0; i < n; i++)
			paint_playing_card(self, list, lattice_game_cards_get_card(game, seat, i), x + 140.0f + (gfloat)i * (CARD_W * 0.72f), y + 3.0f);
		{
			gfloat left = x + 152.0f + (gfloat)MAX(n, 1u) * CARD_W * 0.72f + CARD_W * 0.28f;

			/* the check of a deal: said only when it failed */
			lattice_lrg_paint_label(self, list, cheat ? "\xe2\x9a\xa0 the last deal did not check out" : money->str, left, y + 22.0f,
			                        MAX(20.0f, x + width - 12.0f - left), 12.5f, LRG_FACE_REGULAR, cheat ? &bad : &dim);
		}
		g_string_free(money, TRUE);
	}
}

/* ── the row in the room ──────────────────────────────────────────────── */

static gboolean
is_invited(
	LatticeGame *game
){
	gint own = lattice_game_get_own_seat(game);

	return lattice_game_get_status(game) == LATTICE_GAME_STATUS_WAITING && own >= 0 && !lattice_game_get_joined(game, (guint)own);
}

/* How tall a game is in a row @width wide. */
gfloat
lattice_lrg_game_height(
	LatticeGame *game,
	gfloat       width
){
	gfloat h = 48.0f + 38.0f;

	(void)width;
	if (has_board(game) && !is_table(game))
		h += SMALL + 8.0f;
	return h;
}

void
lattice_lrg_game_paint(
	LatticeLrgView *view,
	LatticeGame    *game,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width,
	const GrlColor *ink,
	const GrlColor *soft
){
	LatticeLrgBackend *self = view->lattice;
	const gchar *room = view->pane != NULL ? view->pane->room_id : NULL;
	g_autofree gchar *title = title_of(self, game, room);
	g_autofree gchar *status = lattice_game_dup_status_text(game);
	gboolean own = lattice_game_is_own_turn(game);
	GrlColor hot = lattice_lrg_color(self->palette.highlight, 1.0);

	lattice_lrg_paint_label(self, list, title, x, y, width, 14.5f, LRG_FACE_BOLD, ink);
	lattice_lrg_paint_label(self, list, status, x, y + 22.0f, width, 12.5f, own ? LRG_FACE_BOLD : LRG_FACE_REGULAR, own ? &hot : soft);
	y += 48.0f;
	if (has_board(game) && !is_table(game))
	{
		gint seat = lattice_game_get_own_seat(game);

		if (lattice_game_get_kind(game) == LATTICE_GAME_KIND_CHESS)
			paint_chess(self, NULL, list, game, NULL, x, y, SMALL);
		else
			/* the sea one fires at; the own one is seen on the page */
			paint_sea(self, NULL, list, game, NULL, seat >= 0 ? (guint)(1 - seat) : 0, NULL, x, y, SMALL);
		(void)lattice_lrg_view_hit(view, x, y, SMALL, SMALL, LATTICE_LRG_HIT_GAME, NULL);
		y += SMALL + 8.0f;
	}
	if (is_invited(game))
	{
		lattice_lrg_paint_button(view, list, LRG_ICON_NONE, "Join", x, y, 72.0f, 30.0f, TRUE, LATTICE_LRG_HIT_GAME_JOIN);
		lattice_lrg_paint_ink_button(view, list, "Decline", x + 80.0f, y, 80.0f, 30.0f, ink, LATTICE_LRG_HIT_GAME_DECLINE);
		return;
	}
	lattice_lrg_paint_ink_button(view, list, own ? "Your move" : "Open", x, y, 100.0f, 30.0f, ink, LATTICE_LRG_HIT_GAME);
}

gboolean
lattice_lrg_game_clicked(
	LatticeLrgPane *pane,
	LatticeGame    *game,
	gint            id
){
	g_autoptr(GError) error = NULL;

	switch (id)
	{
	case LATTICE_LRG_HIT_GAME:
		lattice_lrg_open_game(pane->self, game, pane->room_id);
		return TRUE;
	case LATTICE_LRG_HIT_GAME_JOIN:
		if (lattice_game_join(game, &error))
			lattice_lrg_open_game(pane->self, game, pane->room_id);
		break;
	case LATTICE_LRG_HIT_GAME_DECLINE:
		(void)lattice_game_decline(game, &error);
		break;
	default:
		return FALSE;
	}
	if (error != NULL)
		lattice_lrg_set_status(pane->self, error->message);
	return TRUE;
}

/* ── the page ─────────────────────────────────────────────────────────── */

static void
play_free(
	gpointer data
){
	Play *g = data;

	/* where the ships were to go is nobody's business */
	if (g->fleet != NULL)
		lattice_secret_free(g->fleet);
	g_object_unref(g->game);
	g_free(g->room_id);
	g_free(g);
}

static void
play_closed(
	LatticeLrgForm *form
){
	Play *g = form->data;

	g_clear_signal_handler(&g->changed_id, g->game);
}

static gfloat
board_width(
	LatticeLrgForm *form
){
	/* as tall as the page has space for, on any window */
	return CLAMP((gfloat)form->self->height - 260.0f, 220.0f, 560.0f);
}

static void
play_fill(
	LatticeLrgForm *form
){
	Play *g = form->data;
	LatticeGame *game = g->game;
	LatticeGameKind kind = lattice_game_get_kind(game);
	g_autofree gchar *status = lattice_game_dup_status_text(game);
	LatticeCardAction may = is_table(game) ? lattice_game_cards_get_actions(game) : LATTICE_CARD_ACTION_NONE;
	LatticeLrgFormRow *row;

	lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "status", status, NULL)->strong = lattice_game_is_own_turn(game);
	if (is_invited(game))
	{
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "join", "You are invited", NULL, "Join");
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "decline", "Not this time", NULL, "Decline");
	}
	g->board = board_width(form);
	if (has_board(game))
	{
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "board", NULL, NULL);
		row->height = is_table(game) ? table_height(game) + 10.0 : (gdouble)g->board + 14.0;
		if (kind == LATTICE_GAME_KIND_BATTLESHIP)
			row->height = lattice_game_battleship_needs_layout(game) ? (gdouble)g->board + 34.0
			              : MIN((gdouble)g->board, SEAS) + 34.0;
	}
	if (kind == LATTICE_GAME_KIND_BATTLESHIP && lattice_game_battleship_needs_layout(game))
	{
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "shuffle", "Another way to lie", NULL, "Shuffle");
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "place", "Keep them there", "They cannot be moved afterwards.",
		                           "Place the fleet");
	}
	if (kind == LATTICE_GAME_KIND_CHESS && has_board(game))
	{
		g_autofree gchar *moves = chess_moves(game);

		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "moves", *moves != '\0' ? moves : "No moves yet", NULL);
	}
	if ((may & LATTICE_CARD_ACTION_CHECK) != 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "check", "Stay in for nothing", NULL, "Check");
	if ((may & LATTICE_CARD_ACTION_CALL) != 0)
	{
		g_autofree gchar *label = g_strdup_printf("Call %u", lattice_game_cards_get_to_call(game));

		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "call", "Match the bet", NULL, label);
	}
	if ((may & LATTICE_CARD_ACTION_HIT) != 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "hit", "One more card", NULL, "Hit");
	if ((may & LATTICE_CARD_ACTION_STAND) != 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "stand", "Enough", NULL, "Stand");
	if ((may & LATTICE_CARD_ACTION_DOUBLE) != 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "double", "Twice the bet, one card", NULL, "Double");
	if ((may & LATTICE_CARD_ACTION_RAISE) != 0)
	{
		gboolean blackjack = kind == LATTICE_GAME_KIND_BLACKJACK;
		guint own = (guint)MAX(0, lattice_game_get_own_seat(game));
		guint low = lattice_game_cards_get_min_raise(game);
		guint high = blackjack ? MIN(500u, lattice_game_cards_get_chips(game, own))
		             : lattice_game_cards_get_chips(game, own) + lattice_game_cards_get_bet(game, own);
		g_autofree gchar *value = NULL;

		low = MIN(low, high);
		g->amount = CLAMP(g->amount, low, high);
		value = g_strdup_printf("%u", g->amount);
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_NUMBER, NULL, "amount", blackjack ? "Your bet" : "Raise to", NULL, value);
		row->draft = TRUE;
		row->min = (gdouble)low;
		row->max = (gdouble)MAX(high, low + 1);
		row->step = blackjack ? 10.0 : 20.0;
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "raise", blackjack ? "Put it on the table" : "Raise", NULL,
		                           blackjack ? "Bet" : "Raise");
	}
	if ((may & LATTICE_CARD_ACTION_ALL_IN) != 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "all-in", "Everything you have", NULL, "All in");
	if ((may & LATTICE_CARD_ACTION_FOLD) != 0)
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "fold", "Out of this hand", NULL, "Fold")->danger = TRUE;
	if (lattice_game_get_status(game) == LATTICE_GAME_STATUS_PLAYING && lattice_game_get_own_seat(game) >= 0)
		lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "resign", is_table(game) ? "Leave the table" : "Give up", NULL,
		                     is_table(game) ? "Leave\xe2\x80\xa6" : "Resign\xe2\x80\xa6")->danger = TRUE;
}

static void
play_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	Play *g = form->data;
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	guint n = lattice_game_get_n_actions(g->game);
	/* never larger than its row, or it covers the ones under it */
	gfloat size = MIN(g->board, width);

	(void)id;
	/* the window has another height now: the row is made for it */
	if (board_width(form) != g->board)
		lattice_lrg_form_update_later(form);
	if (n != g->n_actions)
	{
		/* the first time nothing moved: it was so already */
		g->moved_at = g->n_actions != 0 ? self->clock : -1.0;
		if (g->n_actions != 0)
			lattice_lrg_burst(self, LRG_BURST_REACT, x + width * 0.5f, y + size * 0.5f);
		g->n_actions = n;
	}
	/* the keys are on the board: no button under it looks chosen */
	if (!g->below && !is_table(g->game) && lattice_game_get_status(g->game) == LATTICE_GAME_STATUS_PLAYING &&
	    !(lattice_game_get_kind(g->game) == LATTICE_GAME_KIND_BATTLESHIP && lattice_game_battleship_needs_layout(g->game)))
		g_clear_pointer(&form->selected, g_free);
	switch (lattice_game_get_kind(g->game))
	{
	case LATTICE_GAME_KIND_CHESS:
		paint_chess(self, view, list, g->game, g, x + (width - size) * 0.5f, y, size);
		break;
	case LATTICE_GAME_KIND_BATTLESHIP:
	{
		gint own = lattice_game_get_own_seat(g->game);
		gboolean placing = lattice_game_battleship_needs_layout(g->game);
		guint seat;

		if (placing)
		{
			if (g->fleet == NULL)
				g->fleet = lattice_battleship_layout_random(NULL);
			lattice_lrg_paint_label(self, list, "Your fleet", x, y, width, 12.5f, LRG_FACE_REGULAR, &dim);
			paint_sea(self, NULL, list, g->game, NULL, 0, g->fleet, x + (width - size) * 0.5f, y + 22.0f, size);
			break;
		}
		/* two seas side by side: theirs first, where one fires */
		size = MIN(MIN(size, SEAS), (width - 20.0f) * 0.5f);
		for (seat = 0; seat < 2; seat++)
		{
			guint shown = own >= 0 ? (seat == 0 ? (guint)(1 - own) : (guint)own) : seat;
			gboolean target = own >= 0 && seat == 0 && lattice_game_is_own_turn(g->game) && !lattice_game_get_busy(g->game);
			g_autofree gchar *title = own >= 0 && seat == 1
			                          ? g_strdup_printf("Your fleet (%u afloat)", lattice_game_battleship_get_ships_left(g->game, shown))
			                          : g_strdup_printf("%s's sea (%u afloat)", name_of(self, g->game, g->room_id, (gint)shown),
			                                            lattice_game_battleship_get_ships_left(g->game, shown));
			gfloat left = x + (gfloat)seat * (size + 20.0f);

			lattice_lrg_paint_label(self, list, title, left, y, size, 12.5f, LRG_FACE_REGULAR, &dim);
			paint_sea(self, target ? view : NULL, list, g->game, target ? g : NULL, shown, NULL, left, y + 22.0f, size);
		}
		break;
	}
	case LATTICE_GAME_KIND_BLACKJACK:
	case LATTICE_GAME_KIND_POKER:
	default:
		paint_table(self, list, g->game, g->room_id, x, y, width);
		break;
	}
}

typedef struct
{
	LatticeGame *game;
	gchar       *uci;
} Promotion;

static void
promotion_free(
	gpointer data
){
	Promotion *p = data;

	g_object_unref(p->game);
	g_free(p->uci);
	g_free(p);
}

static void
promotion_fill(
	LatticeLrgForm *form
){
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "q", "Queen", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "r", "Rook", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "b", "Bishop", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "n", "Knight", NULL, NULL);
}

static void
promotion_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Promotion *p = form->data;
	g_autofree gchar *uci = g_strconcat(p->uci, id, NULL);
	g_autoptr(GError) error = NULL;

	if (!lattice_game_chess_move(p->game, uci, &error))
		lattice_lrg_set_status(form->self, error->message);
	lattice_lrg_close_form(form);
}

static const LatticeLrgFormFuncs promotion_funcs = { .name = "promotion", .fill = promotion_fill, .act = promotion_act };

static void
play_hit(
	LatticeLrgForm *form,
	gint            index
){
	Play *g = form->data;
	LatticeLrgBackend *self = form->self;
	g_autoptr(GError) error = NULL;

	if (index < 0 || !has_board(g->game))
		return;
	if (lattice_game_get_kind(g->game) == LATTICE_GAME_KIND_CHESS)
	{
		g_autofree gchar *uci = NULL;
		gboolean promotion = FALSE;

		if (lattice_game_chess_pick(g->game, &g->selected, (guint)index, &uci, &promotion))
		{
			if (promotion)
			{
				Promotion *p = g_new0(Promotion, 1);
				LatticeLrgForm *ask;

				p->game = g_object_ref(g->game);
				p->uci = g_steal_pointer(&uci);
				ask = lattice_lrg_open_form(self, &promotion_funcs, "What does the pawn become?", p, promotion_free);
				if (ask != NULL)
					ask->small = TRUE;
			}
			else
				(void)lattice_game_chess_move(g->game, uci, &error);
		}
	}
	else if (lattice_game_get_kind(g->game) == LATTICE_GAME_KIND_BATTLESHIP && !lattice_game_battleship_needs_layout(g->game))
		(void)lattice_game_battleship_fire(g->game, (guint)index, &error);
	if (error != NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_wake(self);
}

static void
play_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	if (strcmp(id, "amount") == 0)
		((Play *)form->data)->amount = (guint)MAX(0, atoi(value));
	lattice_lrg_form_update(form);
}

static void
on_resign(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	g_autoptr(LatticeGame) game = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && !lattice_game_resign(game, &error))
		lattice_lrg_set_status(self, error->message);
}

static void
play_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	static const struct { const gchar *id; LatticeCardAction action; } actions[] = {
		{ "check", LATTICE_CARD_ACTION_CHECK }, { "call", LATTICE_CARD_ACTION_CALL }, { "hit", LATTICE_CARD_ACTION_HIT },
		{ "stand", LATTICE_CARD_ACTION_STAND }, { "double", LATTICE_CARD_ACTION_DOUBLE }, { "raise", LATTICE_CARD_ACTION_RAISE },
		{ "all-in", LATTICE_CARD_ACTION_ALL_IN }, { "fold", LATTICE_CARD_ACTION_FOLD }
	};
	Play *g = form->data;
	g_autoptr(GError) error = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(actions); i++)
		if (strcmp(id, actions[i].id) == 0)
			(void)lattice_game_cards_act(g->game, actions[i].action,
			                             actions[i].action == LATTICE_CARD_ACTION_RAISE ? g->amount : 0, &error);
	if (strcmp(id, "join") == 0)
		(void)lattice_game_join(g->game, &error);
	else if (strcmp(id, "decline") == 0)
		(void)lattice_game_decline(g->game, &error);
	else if (strcmp(id, "shuffle") == 0)
	{
		gchar *fleet = lattice_battleship_layout_random(&error);

		if (fleet != NULL)
		{
			lattice_secret_free(g->fleet);
			g->fleet = fleet;
		}
	}
	else if (strcmp(id, "place") == 0 && g->fleet != NULL)
	{
		if (lattice_game_battleship_place(g->game, g->fleet, &error))
			g_clear_pointer(&g->fleet, lattice_secret_free);
	}
	else if (strcmp(id, "resign") == 0)
		lattice_lrg_ask_full(form, is_table(g->game) ? "Leave the table?" : "Resign?",
		                     is_table(g->game) ? "Your chips are forfeited; a hand being dealt is void."
		                     : "The game ends and the other player wins.", is_table(g->game) ? "Leave" : "Resign", on_resign,
		                     g_object_ref(g->game), g_object_unref);
	if (error != NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

/* The arrows go over the board, Enter picks up, puts down or fires; under its last row are the buttons. */
static gboolean
play_key(
	LatticeLrgForm *form,
	const gchar    *key
){
	Play *g = form->data;
	gboolean chess = lattice_game_get_kind(g->game) == LATTICE_GAME_KIND_CHESS;
	gint side = chess ? 8 : LATTICE_BATTLESHIP_SIZE;
	gboolean flip = lattice_game_get_own_seat(g->game) == 1;
	gint dx = strcmp(key, "Left") == 0 || strcmp(key, "h") == 0 ? -1 : strcmp(key, "Right") == 0 || strcmp(key, "l") == 0 ? 1 : 0;
	gint dy = strcmp(key, "Up") == 0 || strcmp(key, "k") == 0 ? -1 : strcmp(key, "Down") == 0 || strcmp(key, "j") == 0 ? 1 : 0;
	gint middle = chess ? (gint)lattice_lrg_chess_square(flip, 6, 4) : side * (side / 2) + side / 2;
	guint row = 0;
	guint col = 0;

	if (is_table(g->game) || lattice_game_get_status(g->game) != LATTICE_GAME_STATUS_PLAYING ||
	    (!chess && lattice_game_battleship_needs_layout(g->game)))
		return FALSE;
	if (g->below)
	{
		/* back up from the first button */
		if (dy >= 0 || form->selected == NULL || !lattice_lrg_form_is_first(form))
			return FALSE;
		g->below = FALSE;
		lattice_lrg_wake(form->self);
		return TRUE;
	}
	if (dx == 0 && dy == 0)
	{
		if (strcmp(key, "RET") == 0)
		{
			/* the first one only shows where the keys are: never a button nobody chose */
			if (g->cursor >= 0)
				play_hit(form, g->cursor);
			else
				g->cursor = middle;
			lattice_lrg_wake(form->self);
			return TRUE;
		}
		if (strcmp(key, "ESC") == 0 && g->selected >= 0)
		{
			g->selected = -1;
			lattice_lrg_wake(form->self);
			return TRUE;
		}
		return FALSE;
	}
	if (g->cursor < 0)
		g->cursor = middle;
	else
	{
		if (chess)
			lattice_lrg_chess_place(flip, (guint)g->cursor, &row, &col);
		else
		{
			row = (guint)g->cursor / (guint)side;
			col = (guint)g->cursor % (guint)side;
		}
		if (dy > 0 && row + 1 == (guint)side)
		{
			g->below = TRUE;
			lattice_lrg_form_select(form, "resign");
			return TRUE;
		}
		row = (guint)CLAMP((gint)row + dy, 0, side - 1);
		col = (guint)CLAMP((gint)col + dx, 0, side - 1);
		g->cursor = chess ? (gint)lattice_lrg_chess_square(flip, row, col) : (gint)row * side + (gint)col;
	}
	lattice_lrg_wake(form->self);
	return TRUE;
}

static const LatticeLrgFormFuncs play_funcs = {
	.name = "game", .fill = play_fill, .set = play_set, .act = play_act, .draw = play_draw, .closed = play_closed, .key = play_key,
	.hit = play_hit
};

void
lattice_lrg_open_game(
	LatticeLrgBackend *self,
	LatticeGame       *game,
	const gchar       *room_id
){
	Play *g = g_new0(Play, 1);
	g_autofree gchar *title = title_of(self, game, room_id);
	LatticeLrgForm *form;

	g->game = g_object_ref(game);
	g->room_id = g_strdup(room_id);
	g->selected = g->cursor = -1;
	g->moved_at = -1.0;
	form = lattice_lrg_open_form(self, &play_funcs, title, g, play_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	g->changed_id = g_signal_connect_swapped(game, "changed", G_CALLBACK(lattice_lrg_form_update), form);
	lattice_lrg_form_update(form);
}

/* ── a new one ────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeChatController *controller;
	gchar                 *kind;
	gchar                 *who;
} Fresh;

static void
fresh_free(
	gpointer data
){
	Fresh *f = data;

	g_object_unref(f->controller);
	g_free(f->kind);
	g_free(f->who);
	g_free(f);
}

static void
fresh_fill(
	LatticeLrgForm *form
){
	static const LatticeGameKind kinds[] = {
		LATTICE_GAME_KIND_CHESS, LATTICE_GAME_KIND_BATTLESHIP, LATTICE_GAME_KIND_BLACKJACK, LATTICE_GAME_KIND_POKER
	};
	Fresh *f = form->data;
	LatticeLrgFormRow *row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, NULL, "kind", "Game", NULL, f->kind);
	guint i;

	row->choices = g_new0(gchar *, G_N_ELEMENTS(kinds) + 1);
	row->labels = g_new0(gchar *, G_N_ELEMENTS(kinds) + 1);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		row->choices[i] = g_strdup(lattice_game_kind_to_string(kinds[i]));
		row->labels[i] = g_strdup(lattice_game_kind_get_title(kinds[i]));
	}
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "who", "With whom", "@user:server, several with spaces; nobody needs "
	                     "naming in a direct chat.", f->who)->draft = TRUE;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "start", "Invite them", "Moves are messages in this room, encrypted "
	                           "like the rest. Cards are dealt fairly by everybody together; chips are play money.", "Start");
}

static void
fresh_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Fresh *f = form->data;
	gchar **slot = strcmp(id, "kind") == 0 ? &f->kind : &f->who;

	g_free(*slot);
	*slot = g_strdup(value);
	lattice_lrg_form_update(form);
}

static void
fresh_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Fresh *f = form->data;
	g_auto(GStrv) words = g_strsplit_set(f->who != NULL ? f->who : "", " ,", -1);
	g_autoptr(GPtrArray) who = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	LatticeGameKind kind;
	guint i;

	if (strcmp(id, "start") != 0 || !lattice_game_kind_from_string(f->kind, &kind))
		return;
	for (i = 0; words[i] != NULL; i++)
		if (*words[i] != '\0')
			g_ptr_array_add(who, words[i]);
	g_ptr_array_add(who, NULL);
	if (!lattice_chat_controller_start_game(f->controller, kind, (const gchar * const *)who->pdata, &error))
		lattice_lrg_form_say(form, error->message);
	else
		lattice_lrg_close_form(form);
}

static const LatticeLrgFormFuncs fresh_funcs = { .name = "new-game", .fill = fresh_fill, .set = fresh_set, .act = fresh_act };

void
lattice_lrg_open_new_game(
	LatticeLrgBackend *self
){
	Fresh *f;
	LatticeLrgForm *form;

	if (self->pane->controller == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return;
	}
	f = g_new0(Fresh, 1);
	f->controller = g_object_ref(self->pane->controller);
	f->kind = g_strdup(lattice_game_kind_to_string(LATTICE_GAME_KIND_CHESS));
	form = lattice_lrg_open_form(self, &fresh_funcs, "New game", f, fresh_free);
	if (form != NULL)
		form->small = TRUE;
}
