/* lattice-gtk-game.c - games in the GTK frontend: the row's card and the pop-out
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only; every rule is liblattice's (lattice-game.h): the
 * game says whose move it is, which moves are legal, what a cell or a
 * card shows and what a click may do.  One builder (fill()) draws a
 * game twice over:
 *
 *   - the card of a GAME row in the timeline: compact, rebuilt by the
 *     row whenever the game changes;
 *   - the pop-out window ("Pop out" on the card): the same game, large,
 *     following the game's ::changed itself, one window per game.
 *
 * Both are views of the one LatticeGame the bridge keeps, so a move
 * made in either shows in both.  What a view remembers between clicks
 * (the chess piece picked up, the fleet shown before placing, the bet)
 * is its ViewState: on the game for the card, so it survives the row's
 * rebuilds, and in the window for the pop-out.
 *
 * Every string from the network (names, the row's body) reaches a
 * GtkLabel as plain text.
 */

#include "lattice-gtk-private.h"

#include <string.h>

#define CARD_STATE_KEY  "lattice-gtk-game-card-state"
#define WINDOW_KEY      "lattice-gtk-game-window"

typedef struct
{
	gint   selected;   /* chess: the square picked up, or -1 */
	gchar *preview;    /* battleship: the fleet shown before placing */
	guint  amount;     /* cards: the bet or raise to last chosen */
} ViewState;

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeGame       *game;     /* ref */
	gchar             *names[LATTICE_GAME_MAX_PLAYERS];
	gboolean           large;
	gboolean           compact;   /* on a phone (the window is narrow): as wide as that has */
	AdwOverlaySplitView *split;    /* collapsed on a phone; folded and unfolded, the view follows */
	gulong             split_id;
	ViewState         *state;    /* not owned for the card (on the game) */
	ViewState         *own_state;
	GtkWidget         *root;
	gulong             changed_id;
} GameView;

static void fill(GameView *v);
static void popout(GameView *from);

/* ── Helpers ─────────────────────────────────────────────────────────── */

static void
view_state_free(
	gpointer data
){
	ViewState *s;

	s = data;
	g_free(s->preview);
	g_free(s);
}

static ViewState *
view_state_new(void)
{
	ViewState *s;

	s = g_new0(ViewState, 1);
	s->selected = -1;
	return s;
}

static void
game_view_free(
	gpointer data
){
	GameView *v;
	guint i;

	v = data;
	g_clear_signal_handler(&v->changed_id, v->game);
	if (v->split != NULL)
		g_clear_signal_handler(&v->split_id, v->split);
	g_clear_object(&v->split);
	for (i = 0; i < LATTICE_GAME_MAX_PLAYERS; i++)
		g_free(v->names[i]);
	if (v->own_state != NULL)
		view_state_free(v->own_state);
	g_object_unref(v->game);
	g_free(v);
}

static GtkWidget *
plain_label(
	const gchar *text,
	const gchar *css_class
){
	GtkWidget *label;

	label = gtk_label_new(text);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	if (css_class != NULL)
		gtk_widget_add_css_class(label, css_class);
	return label;
}

static GtkWidget *
small_button(
	const gchar *label,
	const gchar *css_class
){
	GtkWidget *button;

	button = gtk_button_new_with_label(label);
	gtk_widget_add_css_class(button, "small");
	if (css_class != NULL)
		gtk_widget_add_css_class(button, css_class);
	return button;
}

/* Shows a library error the way the rest of lattice does. */
static void
complain(
	GameView     *v,
	const GError *error
){
	if (error != NULL)
		lattice_gtk_toast(v->backend, error->message);
}

static const gchar *
seat_name(
	GameView *v,
	gint      seat
){
	if (seat < 0 || (guint)seat >= lattice_game_get_n_players(v->game) || v->names[seat] == NULL)
		return "?";
	return v->names[seat];
}

static void
clear_box(
	GtkWidget *box
){
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

/* ── Common: join, decline, resign ───────────────────────────────────── */

static void
on_join(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;

	v = user_data;
	if (!lattice_game_join(v->game, &error))
		complain(v, error);
}

static void
on_decline(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;

	v = user_data;
	if (!lattice_game_decline(v->game, &error))
		complain(v, error);
}

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeGame       *game;
} ResignData;

static void
resign_data_free(
	gpointer data
){
	ResignData *d;

	d = data;
	g_object_unref(d->game);
	g_free(d);
}

static void
on_resign_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	ResignData *d;
	g_autoptr(GError) error = NULL;

	d = g_object_get_data(G_OBJECT(dialog), "lattice-resign");
	if (g_strcmp0(response, "resign") != 0 || d == NULL)
		return;
	if (!lattice_game_resign(d->game, &error))
		lattice_gtk_toast(d->backend, error->message);
}

static void
on_resign(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	AdwDialog *dialog;
	ResignData *d;
	gboolean table;

	v = user_data;
	table = lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_BLACKJACK
	        || lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_POKER;
	dialog = adw_alert_dialog_new(table ? "Leave the table?" : "Resign?",
	                              table ? "Your chips are forfeited; a hand being dealt is void."
	                                    : "The game ends and the other player wins.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel",
	                               "resign", table ? "Leave" : "Resign", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "resign", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	/* the dialog keeps what it needs: the view may be rebuilt meanwhile */
	d = g_new0(ResignData, 1);
	d->backend = v->backend;
	d->game = g_object_ref(v->game);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-resign", d, resign_data_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_resign_response), NULL);
	adw_dialog_present(dialog, GTK_WIDGET(button));
}

static void
on_popout(
	GtkButton *button,
	gpointer   user_data
){
	popout(user_data);
}

/* ── Chess ───────────────────────────────────────────────────────────── */

static guint
square_at(
	gboolean flip,
	guint    row,
	guint    col
){
	/* row 0 is the top of the board as drawn */
	return flip ? row * 8 + (7 - col) : (7 - row) * 8 + col;
}

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeGame       *game;
	gchar             *uci;     /* without the promotion piece */
} PromoteData;

static void
promote_data_free(
	gpointer data
){
	PromoteData *d;

	d = data;
	g_object_unref(d->game);
	g_free(d->uci);
	g_free(d);
}

static void
on_promote_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	PromoteData *d;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uci = NULL;

	d = g_object_get_data(G_OBJECT(dialog), "lattice-promote");
	if (d == NULL || strlen(response) != 1 || strchr("qrbn", response[0]) == NULL)
		return;
	uci = g_strconcat(d->uci, response, NULL);
	if (!lattice_game_chess_move(d->game, uci, &error))
		lattice_gtk_toast(d->backend, error->message);
}

/* A pawn reaching the last rank: ask what it becomes. */
static void
ask_promotion(
	GameView    *v,
	GtkWidget   *parent,
	const gchar *uci
){
	AdwDialog *dialog;
	PromoteData *d;

	dialog = adw_alert_dialog_new("Promote to", NULL);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "q", "Queen", "r", "Rook", "b", "Bishop",
	                               "n", "Knight", NULL);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "q");
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "q", ADW_RESPONSE_SUGGESTED);
	d = g_new0(PromoteData, 1);
	d->backend = v->backend;
	d->game = g_object_ref(v->game);
	d->uci = g_strdup(uci);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-promote", d, promote_data_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_promote_response), NULL);
	adw_dialog_present(dialog, parent);
}

/*
 * opens_large:
 *
 * A square of a card in the transcript is smaller than a fingertip, and
 * a finger that means to scroll would play: there a tap on the board
 * opens the game's window, whose squares are the ones to play on.
 */
static gboolean
opens_large(
	GameView *v
){
	if (v->large || !lattice_gtk_is_touch())
		return FALSE;
	popout(v);
	return TRUE;
}

/*
 * on_square:
 *
 * The first click picks up one of the own pieces, the second puts it
 * down: a legal move is sent (a promotion asks for the piece first),
 * anything else picks up another piece or lets go.
 */
static void
on_square(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *uci = NULL;
	gboolean promotion;

	v = user_data;
	if (opens_large(v))
		return;
	if (lattice_game_chess_get_position(v->game) == NULL || !lattice_game_is_own_turn(v->game))
		return;
	if (lattice_game_chess_pick(v->game, &v->state->selected, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-square")),
	                            &uci, &promotion))
	{
		if (promotion)
			ask_promotion(v, GTK_WIDGET(button), uci);
		else if (!lattice_game_chess_move(v->game, uci, &error))
			complain(v, error);
	}
	fill(v);
}

static GtkWidget *
chess_board(
	GameView *v
){
	LatticeChessPosition *pos;
	GtkWidget *grid;
	g_auto(GStrv) targets = NULL;
	const gchar *last;
	guint last_from;
	guint last_to;
	gint check_sq;
	gboolean flip;
	gboolean have_last;
	guint row;
	guint col;
	guint sq;

	pos = lattice_game_chess_get_position(v->game);
	grid = gtk_grid_new();
	gtk_widget_set_halign(grid, GTK_ALIGN_START);
	flip = lattice_game_get_own_seat(v->game) == 1;

	/* what to highlight: the last move, a king in check, where the piece
	 * picked up may go */
	last = lattice_chess_position_get_last_move(pos);
	have_last = FALSE;
	if (last != NULL && strlen(last) >= 4)
	{
		gchar a[3] = { last[0], last[1], '\0' };
		gchar b[3] = { last[2], last[3], '\0' };

		have_last = lattice_chess_square_from_name(a, &last_from) && lattice_chess_square_from_name(b, &last_to);
	}
	check_sq = -1;
	if (lattice_chess_position_in_check(pos))
	{
		gchar king = lattice_chess_position_get_side_to_move(pos) == LATTICE_CHESS_COLOR_WHITE ? 'K' : 'k';

		for (sq = 0; sq < 64; sq++)
			if (lattice_chess_position_get_piece(pos, sq) == king)
				check_sq = (gint)sq;
	}
	if (v->state->selected >= 0)
		targets = lattice_chess_position_list_moves_from(pos, (guint)v->state->selected);

	for (row = 0; row < 8; row++)
	{
		for (col = 0; col < 8; col++)
		{
			GtkWidget *button;
			guint i;

			sq = square_at(flip, row, col);
			button = gtk_button_new_with_label(lattice_chess_piece_symbol(lattice_chess_position_get_piece(pos, sq)));
			gtk_widget_add_css_class(button, "lattice-chess-square");
			gtk_widget_add_css_class(button, ((sq % 8) + (sq / 8)) % 2 == 1 ? "light" : "dark");
			if (v->large)
				gtk_widget_add_css_class(button, "large");
			if (v->compact)
				gtk_widget_add_css_class(button, "compact");
			if (have_last && (sq == last_from || sq == last_to))
				gtk_widget_add_css_class(button, "last");
			if ((gint)sq == check_sq)
				gtk_widget_add_css_class(button, "check");
			if ((gint)sq == v->state->selected)
				gtk_widget_add_css_class(button, "selected");
			for (i = 0; targets != NULL && targets[i] != NULL; i++)
			{
				gchar t[3] = { targets[i][2], targets[i][3], '\0' };
				guint tsq;

				if (lattice_chess_square_from_name(t, &tsq) && tsq == sq)
					gtk_widget_add_css_class(button, "target");
			}
			{
				g_autofree gchar *name = lattice_chess_square_name(sq);

				gtk_widget_set_tooltip_text(button, name);
			}
			g_object_set_data(G_OBJECT(button), "lattice-square", GUINT_TO_POINTER(sq));
			g_signal_connect(button, "clicked", G_CALLBACK(on_square), v);
			gtk_grid_attach(GTK_GRID(grid), button, (gint)col + (v->large ? 1 : 0), (gint)row, 1, 1);
		}
		/* rank numbers down the side of the large board */
		if (v->large)
		{
			g_autofree gchar *rank = g_strdup_printf("%u", flip ? row + 1 : 8 - row);
			GtkWidget *label = gtk_label_new(rank);

			gtk_widget_add_css_class(label, "lattice-chess-coord");
			gtk_widget_set_margin_end(label, 6);
			gtk_grid_attach(GTK_GRID(grid), label, 0, (gint)row, 1, 1);
		}
	}
	if (v->large)
		for (col = 0; col < 8; col++)
		{
			gchar file[2] = { (gchar)(flip ? 'h' - (gint)col : 'a' + (gint)col), '\0' };
			GtkWidget *label = gtk_label_new(file);

			gtk_widget_add_css_class(label, "lattice-chess-coord");
			gtk_grid_attach(GTK_GRID(grid), label, (gint)col + 1, 8, 1, 1);
		}
	return grid;
}

/* The moves so far as "1. e4 e5 2. Nf3", the newest last. */
static GtkWidget *
chess_moves(
	GameView *v
){
	g_auto(GStrv) moves = NULL;
	GString *text;
	guint i;
	GtkWidget *label;

	moves = lattice_game_chess_dup_moves(v->game);
	text = g_string_new(NULL);
	for (i = 0; moves[i] != NULL; i++)
	{
		if (i % 2 == 0)
			g_string_append_printf(text, "%s%u. ", i == 0 ? "" : "  ", i / 2 + 1);
		else
			g_string_append_c(text, ' ');
		g_string_append(text, moves[i]);
	}
	label = plain_label(text->len > 0 ? text->str : "No moves yet", "lattice-meta");
	g_string_free(text, TRUE);
	return label;
}

static GtkWidget *
chess_view(
	GameView *v
){
	GtkWidget *box;
	GtkWidget *board;

	box = gtk_box_new(v->large && !v->compact ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, 12);
	board = chess_board(v);
	gtk_box_append(GTK_BOX(box), board);
	if (v->large)
	{
		GtkWidget *side = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
		GtkWidget *moves = chess_moves(v);
		g_autofree gchar *white = g_strdup_printf("♔ %s", seat_name(v, 0));
		g_autofree gchar *black = g_strdup_printf("♚ %s", seat_name(v, 1));

		gtk_widget_set_size_request(side, 200, -1);
		gtk_widget_set_hexpand(side, TRUE);
		gtk_box_append(GTK_BOX(side), plain_label(black, "lattice-game-title"));
		gtk_box_append(GTK_BOX(side), plain_label(white, "lattice-game-title"));
		gtk_box_append(GTK_BOX(side), moves);
		gtk_box_append(GTK_BOX(box), side);
	}
	else
	{
		g_auto(GStrv) moves = lattice_game_chess_dup_moves(v->game);
		guint n = g_strv_length(moves);

		if (n > 0)
		{
			g_autofree gchar *line = g_strdup_printf("Last move: %s", moves[n - 1]);

			gtk_box_append(GTK_BOX(box), plain_label(line, "lattice-meta"));
		}
	}
	return box;
}

/* ── Battleship ──────────────────────────────────────────────────────── */

static void
on_fire(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;

	v = user_data;
	if (opens_large(v))
		return;
	if (!lattice_game_battleship_fire(v->game, GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-cell")),
	                                  &error))
		complain(v, error);
}

static void
on_reroll(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;
	gchar *layout;

	v = user_data;
	layout = lattice_battleship_layout_random(&error);
	if (layout == NULL)
	{
		complain(v, error);
		return;
	}
	g_free(v->state->preview);
	v->state->preview = layout;
	fill(v);
}

static void
on_place(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;

	v = user_data;
	if (v->state->preview == NULL)
		return;
	if (!lattice_game_battleship_place(v->game, v->state->preview, &error))
		complain(v, error);
	g_clear_pointer(&v->state->preview, g_free);
	fill(v);
}

/*
 * sea:
 *
 * One 10x10 board.  @target: the opponent's, clickable to fire while it
 * is this client's turn; otherwise shown (with @preview's ships while a
 * fleet is being placed).
 */
static GtkWidget *
sea(
	GameView    *v,
	guint        seat,
	gboolean     target,
	const gchar *preview
){
	GtkWidget *box;
	GtkWidget *grid;
	guint cell;
	gboolean may_fire;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	grid = gtk_grid_new();
	may_fire = target && lattice_game_is_own_turn(v->game) && !lattice_game_get_busy(v->game);
	for (cell = 0; cell < LATTICE_BATTLESHIP_SIZE * LATTICE_BATTLESHIP_SIZE; cell++)
	{
		LatticeBattleshipCell shown;
		GtkWidget *w;
		const gchar *mark;
		const gchar *css;

		shown = lattice_game_battleship_get_cell(v->game, seat, cell);
		if (preview != NULL && lattice_battleship_layout_ship_at(preview, cell) >= 0)
			shown = LATTICE_BATTLESHIP_CELL_SHIP;
		switch (shown)
		{
		case LATTICE_BATTLESHIP_CELL_SHIP:    mark = "";       css = "ship";    break;
		case LATTICE_BATTLESHIP_CELL_MISS:    mark = "•"; css = "miss";    break;
		case LATTICE_BATTLESHIP_CELL_HIT:     mark = "✕"; css = "hit";     break;
		case LATTICE_BATTLESHIP_CELL_SUNK:    mark = "✕"; css = "sunk";    break;
		case LATTICE_BATTLESHIP_CELL_PENDING: mark = "?";      css = "pending"; break;
		case LATTICE_BATTLESHIP_CELL_EMPTY:
		default:                              mark = "";       css = NULL;      break;
		}
		if (may_fire && shown == LATTICE_BATTLESHIP_CELL_EMPTY)
		{
			w = gtk_button_new_with_label(mark);
			g_object_set_data(G_OBJECT(w), "lattice-cell", GUINT_TO_POINTER(cell));
			g_signal_connect(w, "clicked", G_CALLBACK(on_fire), v);
		}
		else
			w = gtk_label_new(mark);
		gtk_widget_add_css_class(w, "lattice-sea-cell");
		if (v->large)
			gtk_widget_add_css_class(w, "large");
		if (v->compact)
			gtk_widget_add_css_class(w, "compact");
		if (css != NULL)
			gtk_widget_add_css_class(w, css);
		{
			g_autofree gchar *name = lattice_battleship_cell_name(cell);

			gtk_widget_set_tooltip_text(w, name);
		}
		gtk_grid_attach(GTK_GRID(grid), w, (gint)(cell % LATTICE_BATTLESHIP_SIZE),
		                (gint)(cell / LATTICE_BATTLESHIP_SIZE), 1, 1);
	}
	gtk_box_append(GTK_BOX(box), grid);
	return box;
}

static GtkWidget *
battleship_view(
	GameView *v
){
	GtkWidget *box;
	GtkWidget *boards;
	gint own;
	guint other;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	own = lattice_game_get_own_seat(v->game);
	boards = gtk_box_new(v->large && !v->compact ? GTK_ORIENTATION_HORIZONTAL : GTK_ORIENTATION_VERTICAL, 16);

	/* placing: a random fleet to look at, reroll, then commit to it */
	if (lattice_game_battleship_needs_layout(v->game))
	{
		GtkWidget *row = lattice_gtk_wrap_row_new(6);
		GtkWidget *reroll = small_button("Shuffle fleet", NULL);
		GtkWidget *place = small_button("Place fleet", "suggested-action");

		if (v->state->preview == NULL)
			v->state->preview = lattice_battleship_layout_random(NULL);
		g_signal_connect(reroll, "clicked", G_CALLBACK(on_reroll), v);
		g_signal_connect(place, "clicked", G_CALLBACK(on_place), v);
		adw_wrap_box_append(ADW_WRAP_BOX(row), reroll);
		adw_wrap_box_append(ADW_WRAP_BOX(row), place);
		gtk_box_append(GTK_BOX(boards), sea(v, (guint)own, FALSE, v->state->preview));
		gtk_box_append(GTK_BOX(box), boards);
		gtk_box_append(GTK_BOX(box), row);
		return box;
	}

	if (own >= 0)
	{
		GtkWidget *mine = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		GtkWidget *theirs = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		g_autofree gchar *their_title = NULL;
		g_autofree gchar *my_title = NULL;

		other = (guint)(1 - own);
		their_title = g_strdup_printf("%s's sea (%u afloat)", seat_name(v, (gint)other),
		                              lattice_game_battleship_get_ships_left(v->game, other));
		my_title = g_strdup_printf("Your fleet (%u afloat)", lattice_game_battleship_get_ships_left(v->game, (guint)own));
		gtk_box_append(GTK_BOX(theirs), plain_label(their_title, "lattice-meta"));
		gtk_box_append(GTK_BOX(theirs), sea(v, other, TRUE, NULL));
		gtk_box_append(GTK_BOX(mine), plain_label(my_title, "lattice-meta"));
		gtk_box_append(GTK_BOX(mine), sea(v, (guint)own, FALSE, NULL));
		gtk_box_append(GTK_BOX(boards), theirs);
		gtk_box_append(GTK_BOX(boards), mine);
	}
	else
	{
		guint seat;

		for (seat = 0; seat < 2; seat++)
		{
			GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);

			gtk_box_append(GTK_BOX(col), plain_label(seat_name(v, (gint)seat), "lattice-meta"));
			gtk_box_append(GTK_BOX(col), sea(v, seat, FALSE, NULL));
			gtk_box_append(GTK_BOX(boards), col);
		}
	}
	gtk_box_append(GTK_BOX(box), boards);
	return box;
}

/* ── Cards ───────────────────────────────────────────────────────────── */

static GtkWidget *
playing_card(
	GameView *v,
	gint      card
){
	GtkWidget *label;
	g_autofree gchar *name = NULL;

	if (card == LATTICE_CARD_NONE)
		label = gtk_label_new("\xf0\x9f\x82\xa0");
	else
	{
		name = lattice_card_name(card);
		/* the phone check (lattice-gtk-fit.c) measures the widest hand, not
		 * the one that happened to be dealt */
		label = gtk_label_new(g_getenv("LATTICE_GUI_SMOKE_FIT") != NULL ? "10\xe2\x99\xa5" : name);
	}
	gtk_widget_add_css_class(label, "lattice-playing-card");
	if (v->large && !v->compact)
		gtk_widget_add_css_class(label, "large");
	if (card == LATTICE_CARD_NONE)
		gtk_widget_add_css_class(label, "down");
	else if (lattice_card_is_red(card))
		gtk_widget_add_css_class(label, "red");
	return label;
}

static void
on_card_action(
	GtkButton *button,
	gpointer   user_data
){
	GameView *v;
	g_autoptr(GError) error = NULL;
	LatticeCardAction action;
	GtkWidget *spin;
	guint amount;

	v = user_data;
	action = (LatticeCardAction)GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-action"));
	spin = g_object_get_data(G_OBJECT(button), "lattice-amount");
	amount = 0;
	if (spin != NULL)
	{
		amount = (guint)gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(spin));
		v->state->amount = amount;
	}
	if (!lattice_game_cards_act(v->game, action, amount, &error))
		complain(v, error);
}

static GtkWidget *
action_button(
	GameView          *v,
	const gchar       *label,
	LatticeCardAction  action,
	GtkWidget         *spin,
	const gchar       *css_class
){
	GtkWidget *button;

	button = small_button(label, css_class);
	g_object_set_data(G_OBJECT(button), "lattice-action", GUINT_TO_POINTER((guint)action));
	if (spin != NULL)
		g_object_set_data(G_OBJECT(button), "lattice-amount", spin);
	g_signal_connect(button, "clicked", G_CALLBACK(on_card_action), v);
	return button;
}

/* The own player's choices, from lattice_game_cards_get_actions(). */
static GtkWidget *
card_actions(
	GameView *v
){
	GtkWidget *row;
	LatticeCardAction acts;
	gint own;
	gboolean blackjack;

	acts = lattice_game_cards_get_actions(v->game);
	if (acts == LATTICE_CARD_ACTION_NONE)
		return NULL;
	own = lattice_game_get_own_seat(v->game);
	blackjack = lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_BLACKJACK;
	/* hold'em has five of them: more than a phone is wide */
	row = lattice_gtk_wrap_row_new(6);
	adw_wrap_box_set_align(ADW_WRAP_BOX(row), 0.0f);

	if (acts & LATTICE_CARD_ACTION_FOLD)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "Fold", LATTICE_CARD_ACTION_FOLD, NULL, "destructive-action"));
	if (acts & LATTICE_CARD_ACTION_CHECK)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "Check", LATTICE_CARD_ACTION_CHECK, NULL, NULL));
	if (acts & LATTICE_CARD_ACTION_CALL)
	{
		g_autofree gchar *label = g_strdup_printf("Call %u", lattice_game_cards_get_to_call(v->game));

		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, label, LATTICE_CARD_ACTION_CALL, NULL, NULL));
	}
	if (acts & LATTICE_CARD_ACTION_HIT)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "Hit", LATTICE_CARD_ACTION_HIT, NULL, "suggested-action"));
	if (acts & LATTICE_CARD_ACTION_STAND)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "Stand", LATTICE_CARD_ACTION_STAND, NULL, NULL));
	if (acts & LATTICE_CARD_ACTION_DOUBLE)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "Double", LATTICE_CARD_ACTION_DOUBLE, NULL, NULL));
	if (acts & LATTICE_CARD_ACTION_RAISE)
	{
		GtkWidget *spin;
		guint lo;
		guint hi;
		guint chips;

		/* a bet (blackjack) or a total to raise to (hold'em), within
		 * what the library allows */
		chips = lattice_game_cards_get_chips(v->game, (guint)own);
		lo = lattice_game_cards_get_min_raise(v->game);
		hi = blackjack ? MIN(500u, chips) : chips + lattice_game_cards_get_bet(v->game, (guint)own);
		if (lo > hi)
			lo = hi;
		spin = gtk_spin_button_new_with_range(lo, MAX(lo, hi), blackjack ? 10 : 20);
		gtk_spin_button_set_value(GTK_SPIN_BUTTON(spin), CLAMP(v->state->amount, lo, hi));
		adw_wrap_box_append(ADW_WRAP_BOX(row), spin);
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, blackjack ? "Bet" : "Raise to", LATTICE_CARD_ACTION_RAISE,
		                                           spin, "suggested-action"));
	}
	if (acts & LATTICE_CARD_ACTION_ALL_IN)
		adw_wrap_box_append(ADW_WRAP_BOX(row), action_button(v, "All in", LATTICE_CARD_ACTION_ALL_IN, NULL, NULL));
	return row;
}

static GtkWidget *
cards_view(
	GameView *v
){
	GtkWidget *box;
	GtkWidget *table;
	GtkWidget *actions;
	guint n_table;
	guint i;
	guint seat;
	gint turn;
	gint button;
	gboolean blackjack;

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	blackjack = lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_BLACKJACK;
	turn = lattice_game_get_turn(v->game);
	button = lattice_game_cards_get_button(v->game);

	/* the dealer's hand or the board */
	table = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	gtk_box_append(GTK_BOX(table), plain_label(blackjack ? "Dealer" : "Board", "lattice-game-title"));
	n_table = lattice_game_cards_get_n_table_cards(v->game);
	for (i = 0; i < n_table; i++)
		gtk_box_append(GTK_BOX(table), playing_card(v, lattice_game_cards_get_table_card(v->game, i)));
	{
		g_autofree gchar *pot = g_strdup_printf("%s %u", blackjack ? "bets" : "pot",
		                                        lattice_game_cards_get_pot(v->game));
		GtkWidget *label = plain_label(pot, "lattice-meta");

		gtk_widget_set_hexpand(label, TRUE);
		gtk_label_set_xalign(GTK_LABEL(label), 1.0f);
		/* five cards leave a phone no room for the pot beside them */
		gtk_box_append(GTK_BOX(v->compact ? box : table), label);
	}
	gtk_box_prepend(GTK_BOX(box), table);

	/* every seat: name, chips, bet, cards, how the last hand went */
	for (seat = 0; seat < lattice_game_get_n_players(v->game); seat++)
	{
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
		g_autofree gchar *who = NULL;
		g_autofree gchar *money = NULL;
		g_autofree gchar *note = lattice_game_cards_dup_seat_note(v->game, seat);
		gint audit = lattice_game_cards_get_audit(v->game, seat);
		GtkWidget *name;
		GtkWidget *seat_box = row;
		guint n;

		/* on a phone the chips go below the name and the cards */
		if (v->compact)
		{
			seat_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
			gtk_box_append(GTK_BOX(seat_box), row);
		}
		gtk_widget_add_css_class(seat_box, "lattice-card-seat");
		if ((gint)seat == turn)
			gtk_widget_add_css_class(seat_box, "turn");
		who = g_strdup_printf("%s%s%s", (gint)seat == button ? "Ⓑ " : "", seat_name(v, (gint)seat),
		                      (gint)seat == lattice_game_get_own_seat(v->game)
		                      && g_ascii_strcasecmp(seat_name(v, (gint)seat), "you") != 0 ? " (you)" : "");
		name = plain_label(who, (gint)seat == turn ? "lattice-game-turn" : NULL);
		/* on a phone with larger text two tens leave no more than this */
		gtk_widget_set_size_request(name, v->compact ? 64 : v->large ? 160 : 110, -1);
		gtk_box_append(GTK_BOX(row), name);
		n = lattice_game_cards_get_n_cards(v->game, seat);
		for (i = 0; i < n; i++)
			gtk_box_append(GTK_BOX(row), playing_card(v, lattice_game_cards_get_card(v->game, seat, i)));
		if (lattice_game_cards_get_bet(v->game, seat) > 0)
			money = g_strdup_printf("%u chips, bet %u", lattice_game_cards_get_chips(v->game, seat),
			                        lattice_game_cards_get_bet(v->game, seat));
		else
			money = g_strdup_printf("%u chips", lattice_game_cards_get_chips(v->game, seat));
		{
			GString *meta = g_string_new(money);
			GtkWidget *label;

			if (note != NULL)
				g_string_append_printf(meta, " — %s", note);
			/* the previous deal's check: shown only when it says something */
			if (audit < 0)
				g_string_append(meta, " — ⚠ the last deal did not check out");
			label = plain_label(meta->str, audit < 0 ? "lattice-failed" : "lattice-meta");
			gtk_widget_set_hexpand(label, TRUE);
			gtk_label_set_xalign(GTK_LABEL(label), v->compact ? 0.0f : 1.0f);
			gtk_box_append(GTK_BOX(seat_box), label);
			g_string_free(meta, TRUE);
		}
		gtk_box_append(GTK_BOX(box), seat_box);
	}

	actions = card_actions(v);
	if (actions != NULL)
		gtk_box_append(GTK_BOX(box), actions);
	return box;
}

/* ── The view ────────────────────────────────────────────────────────── */

/*
 * fill:
 *
 * (Re)draws a view from the game: the title, the status line, the
 * invitation, the board of its kind, and the footer.
 */
static void
fill(
	GameView *v
){
	GtkWidget *head;
	GtkWidget *title;
	GtkWidget *status_row;
	GtkWidget *footer;
	LatticeGameStatus status;
	g_autofree gchar *line = NULL;
	gint own;
	guint i;

	clear_box(v->root);
	v->compact = v->split != NULL && adw_overlay_split_view_get_collapsed(v->split);
	status = lattice_game_get_status(v->game);
	own = lattice_game_get_own_seat(v->game);

	/* title: the game and its players, and the pop-out button on the card */
	head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_box_append(GTK_BOX(head), gtk_image_new_from_icon_name("applications-games-symbolic"));
	{
		GString *t = g_string_new(lattice_game_kind_get_title(lattice_game_get_kind(v->game)));

		for (i = 0; i < lattice_game_get_n_players(v->game); i++)
			g_string_append_printf(t, "%s%s", i == 0 ? ": " : (lattice_game_get_n_players(v->game) == 2 ? " vs " : ", "),
			                       seat_name(v, (gint)i));
		title = plain_label(t->str, "lattice-game-title");
		g_string_free(t, TRUE);
	}
	gtk_widget_set_hexpand(title, TRUE);
	gtk_box_append(GTK_BOX(head), title);
	if (!v->large)
	{
		GtkWidget *pop = gtk_button_new_from_icon_name("window-new-symbolic");

		gtk_widget_add_css_class(pop, "flat");
		gtk_widget_set_tooltip_text(pop, "Pop out into a window");
		g_signal_connect(pop, "clicked", G_CALLBACK(on_popout), v);
		gtk_box_append(GTK_BOX(head), pop);
	}
	gtk_box_append(GTK_BOX(v->root), head);

	/* status: whose move, or how it ended; a spinner while the protocol works */
	status_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	line = lattice_game_dup_status_text(v->game);
	gtk_box_append(GTK_BOX(status_row), plain_label(line, lattice_game_is_own_turn(v->game)
	                                                      ? "lattice-game-turn" : "lattice-meta"));
	if (status == LATTICE_GAME_STATUS_PLAYING && lattice_game_get_busy(v->game))
	{
		GtkWidget *spinner = adw_spinner_new();

		gtk_box_append(GTK_BOX(status_row), spinner);
	}
	gtk_box_append(GTK_BOX(v->root), status_row);

	/* an invitation to this client's player */
	if (status == LATTICE_GAME_STATUS_WAITING && own >= 0 && !lattice_game_get_joined(v->game, (guint)own))
	{
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		GtkWidget *join = small_button("Join", "suggested-action");
		GtkWidget *decline = small_button("Decline", NULL);

		g_signal_connect(join, "clicked", G_CALLBACK(on_join), v);
		g_signal_connect(decline, "clicked", G_CALLBACK(on_decline), v);
		gtk_box_append(GTK_BOX(row), join);
		gtk_box_append(GTK_BOX(row), decline);
		gtk_box_append(GTK_BOX(v->root), row);
	}

	/* the board once the game runs (and after it ended, as it ended) */
	if (status != LATTICE_GAME_STATUS_WAITING && status != LATTICE_GAME_STATUS_CANCELLED)
	{
		switch (lattice_game_get_kind(v->game))
		{
		case LATTICE_GAME_KIND_BATTLESHIP:
			gtk_box_append(GTK_BOX(v->root), battleship_view(v));
			break;
		case LATTICE_GAME_KIND_BLACKJACK:
		case LATTICE_GAME_KIND_POKER:
			gtk_box_append(GTK_BOX(v->root), cards_view(v));
			break;
		case LATTICE_GAME_KIND_CHESS:
		default:
			gtk_box_append(GTK_BOX(v->root), chess_view(v));
			break;
		}
	}

	if (status == LATTICE_GAME_STATUS_PLAYING && own >= 0)
	{
		footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		{
			gboolean table = lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_BLACKJACK
			                 || lattice_game_get_kind(v->game) == LATTICE_GAME_KIND_POKER;
			GtkWidget *resign = small_button(table ? "Leave table" : "Resign", "flat");

			gtk_widget_set_halign(resign, GTK_ALIGN_END);
			gtk_widget_set_hexpand(resign, TRUE);
			g_signal_connect(resign, "clicked", G_CALLBACK(on_resign), v);
			gtk_box_append(GTK_BOX(footer), resign);
		}
		gtk_box_append(GTK_BOX(v->root), footer);
	}
}

/* The window became a phone's, or stopped being one. */
static void
on_collapsed(
	AdwOverlaySplitView *split,
	GParamSpec          *pspec,
	gpointer             user_data
){
	GameView *v = user_data;

	(void)pspec;
	if (v->compact != adw_overlay_split_view_get_collapsed(split))
		fill(v);
}

static GameView *
game_view_new(
	LatticeGtkBackend   *backend,
	LatticeGame         *game,
	const gchar * const *names,
	gboolean             large
){
	GameView *v;
	guint i;

	v = g_new0(GameView, 1);
	v->backend = backend;
	v->game = g_object_ref(game);
	v->large = large;
	for (i = 0; i < lattice_game_get_n_players(game) && i < LATTICE_GAME_MAX_PLAYERS; i++)
		v->names[i] = g_strdup(names[i]);
	v->root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	if (backend->split != NULL)
	{
		v->split = g_object_ref(backend->split);
		v->split_id = g_signal_connect(v->split, "notify::collapsed", G_CALLBACK(on_collapsed), v);
	}
	return v;
}

/* ── The pop-out window ──────────────────────────────────────────────── */

static void
on_window_game_changed(
	LatticeGame *game,
	gpointer     user_data
){
	fill(user_data);
}

static void
on_window_destroy(
	GtkWidget *window,
	gpointer   user_data
){
	LatticeGame *game;

	game = user_data;
	if (g_object_get_data(G_OBJECT(game), WINDOW_KEY) == window)
		g_object_set_data(G_OBJECT(game), WINDOW_KEY, NULL);
}

/*
 * popout:
 *
 * The game in a window of its own, large, following every change; one
 * window per game (a second click brings it forward).
 */
static void
popout(
	GameView *from
){
	GtkWidget *existing;
	GtkWidget *window;
	GtkWidget *toolbar;
	GtkWidget *header;
	GtkWidget *scroller;
	GtkWidget *clamp;
	GameView *v;

	/* nothing opens over (or beside) the lock page */
	if (lattice_gtk_is_locked(from->backend))
		return;
	existing = g_object_get_data(G_OBJECT(from->game), WINDOW_KEY);
	if (existing != NULL)
	{
		gtk_window_present(GTK_WINDOW(existing));
		return;
	}

	v = game_view_new(from->backend, from->game, (const gchar * const *)from->names, TRUE);
	v->own_state = view_state_new();
	v->state = v->own_state;
	gtk_widget_add_css_class(v->root, "lattice-game-card");
	gtk_widget_set_margin_start(v->root, 12);
	gtk_widget_set_margin_end(v->root, 12);
	gtk_widget_set_margin_top(v->root, 12);
	gtk_widget_set_margin_bottom(v->root, 12);

	window = adw_window_new();
	gtk_window_set_title(GTK_WINDOW(window), lattice_game_kind_get_title(lattice_game_get_kind(v->game)));
	gtk_window_set_default_size(GTK_WINDOW(window), 820, 700);
	/* AdwWindow asks for 360 px, more than some phones have */
	gtk_widget_set_size_request(window, 300, 200);
	if (v->backend->adw_app != NULL)
		gtk_window_set_application(GTK_WINDOW(window), GTK_APPLICATION(v->backend->adw_app));
	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 1000);
	adw_clamp_set_child(ADW_CLAMP(clamp), v->root);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroller);
	adw_window_set_content(ADW_WINDOW(window), toolbar);

	/* the view lives as long as the window, and follows the game */
	g_object_set_data_full(G_OBJECT(window), "lattice-game-view", v, game_view_free);
	v->changed_id = g_signal_connect(v->game, "changed", G_CALLBACK(on_window_game_changed), v);
	g_object_set_data(G_OBJECT(v->game), WINDOW_KEY, window);
	g_signal_connect_object(window, "destroy", G_CALLBACK(on_window_destroy), v->game, 0);
	fill(v);
	gtk_window_present(GTK_WINDOW(window));
}

/* ── The row's card ──────────────────────────────────────────────────── */

/**
 * lattice_gtk_game_card:
 * @chat: the chat pane
 * @item: a GAME row
 *
 * The game of a GAME row, drawn small in the timeline, with a button to
 * pop it out.  Until the bridge has built the game (or for a start this
 * build cannot read) the row's body says what it is.
 *
 * Returns: (transfer floating): the card
 */
GtkWidget *
lattice_gtk_game_card(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeGame *game;
	GameView *v;
	ViewState *state;
	const gchar *names[LATTICE_GAME_MAX_PLAYERS + 1];
	guint i;

	game = lattice_timeline_item_get_game(item);
	if (game == NULL)
	{
		GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);

		gtk_widget_add_css_class(card, "lattice-game-card");
		gtk_box_append(GTK_BOX(card), plain_label(lattice_timeline_item_get_body(item), "lattice-game-title"));
		return card;
	}

	/* the names of the room's members, not the event's strings */
	for (i = 0; i < lattice_game_get_n_players(game) && i < LATTICE_GAME_MAX_PLAYERS; i++)
		names[i] = lattice_gtk_chat_member_name(chat, lattice_game_get_player(game, i));
	names[i] = NULL;

	state = g_object_get_data(G_OBJECT(game), CARD_STATE_KEY);
	if (state == NULL)
	{
		state = view_state_new();
		g_object_set_data_full(G_OBJECT(game), CARD_STATE_KEY, state, view_state_free);
	}
	v = game_view_new(chat->backend, game, names, FALSE);
	v->state = state;
	gtk_widget_add_css_class(v->root, "lattice-game-card");
	g_object_set_data_full(G_OBJECT(v->root), "lattice-game-view", v, game_view_free);
	fill(v);
	return v->root;
}

/* ── "New game" ──────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget *target;    /* the room it is started in */
	AdwDialog        *dialog;
	GtkWidget        *kind;      /* AdwComboRow */
	GtkWidget        *invitees;  /* AdwEntryRow */
} NewGame;

static void
new_game_free(
	gpointer data
){
	NewGame *ng = data;

	lattice_gtk_target_free(ng->target);
	g_free(ng);
}

static void
on_new_game_start(
	GtkButton *button,
	gpointer   user_data
){
	NewGame *ng;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) invitees = NULL;
	LatticeGameKind kinds[] = {
		LATTICE_GAME_KIND_CHESS, LATTICE_GAME_KIND_BATTLESHIP,
		LATTICE_GAME_KIND_BLACKJACK, LATTICE_GAME_KIND_POKER
	};
	guint pick;
	const gchar *text;

	ng = user_data;
	pick = adw_combo_row_get_selected(ADW_COMBO_ROW(ng->kind));
	if (pick >= G_N_ELEMENTS(kinds) || !lattice_gtk_target_check(ng->target))
		return;
	/* user ids, separated by spaces or commas; checked by the library */
	text = gtk_editable_get_text(GTK_EDITABLE(ng->invitees));
	invitees = lattice_people_split(text);
	if (!lattice_chat_controller_start_game(ng->target->controller, kinds[pick], (const gchar * const *)invitees,
	                                        &error))
	{
		lattice_gtk_target_toast(ng->target, error->message);
		return;
	}
	adw_dialog_close(ng->dialog);
}

/**
 * lattice_gtk_game_dialog:
 * @chat: the chat pane
 *
 * "New game": the game, and who to invite (in a direct chat nobody
 * needs naming).
 */
void
lattice_gtk_game_dialog(
	LatticeGtkChat *chat
){
	NewGame *ng;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *cancel;
	GtkWidget *start;
	GtkWidget *page;
	GtkWidget *group;
	GtkStringList *kinds;

	if (chat->controller == NULL)
		return;
	ng = g_new0(NewGame, 1);
	ng->target = lattice_gtk_target_new(chat);
	ng->dialog = adw_dialog_new();
	adw_dialog_set_title(ng->dialog, "New game");
	adw_dialog_set_content_width(ng->dialog, 420);
	g_object_set_data_full(G_OBJECT(ng->dialog), "lattice-new-game", ng, new_game_free);

	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	cancel = gtk_button_new_with_label("Cancel");
	g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(adw_dialog_close), ng->dialog);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), cancel);
	start = gtk_button_new_with_label("Start");
	gtk_widget_add_css_class(start, "suggested-action");
	g_signal_connect(start, "clicked", G_CALLBACK(on_new_game_start), ng);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), start);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);

	page = adw_preferences_page_new();
	group = adw_preferences_group_new();
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Moves are messages in this room, end-to-end encrypted like the rest. "
	                                      "Card games deal a fair deck nobody controls; chips are play money.");
	kinds = gtk_string_list_new(NULL);
	gtk_string_list_append(kinds, lattice_game_kind_get_title(LATTICE_GAME_KIND_CHESS));
	gtk_string_list_append(kinds, lattice_game_kind_get_title(LATTICE_GAME_KIND_BATTLESHIP));
	gtk_string_list_append(kinds, lattice_game_kind_get_title(LATTICE_GAME_KIND_BLACKJACK));
	gtk_string_list_append(kinds, lattice_game_kind_get_title(LATTICE_GAME_KIND_POKER));
	ng->kind = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(ng->kind), "Game");
	adw_combo_row_set_model(ADW_COMBO_ROW(ng->kind), G_LIST_MODEL(kinds));
	g_object_unref(kinds);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), ng->kind);
	ng->invitees = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(ng->invitees), "Invite (a name or @user:server, ...; empty in a DM)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), ng->invitees);
	/* whoever is in the room can play too: nobody is left out */
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group),
	                          lattice_gtk_people_new(chat->backend, ng->invitees, NULL, TRUE));
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), page);
	adw_dialog_set_child(ng->dialog, view);
	adw_dialog_present(ng->dialog, chat->backend->window);
}

/*
 * lattice_gtk_game_screenshot:
 *
 * LATTICE_SCREENSHOT_GAME=<kind> (screenshots and gui runs, only ever on
 * the private headless display): pops out the open room's first game of
 * that kind and returns its window, which the screenshot then captures.
 */
GtkWidget *
lattice_gtk_game_screenshot(
	LatticeGtkChat *chat,
	const gchar    *kind
){
	LatticeTimelineModel *timeline;
	LatticeGameKind want;
	guint i;

	if (chat->room_id == NULL || !lattice_game_kind_from_string(kind, &want))
		return NULL;
	timeline = lattice_app_get_timeline(chat->backend->app, chat->room_id);
	for (i = 0; timeline != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);
		LatticeGame *game = lattice_timeline_item_get_game(item);
		const gchar *names[LATTICE_GAME_MAX_PLAYERS + 1];
		GameView *v;
		guint k;

		if (game == NULL || lattice_game_get_kind(game) != want)
			continue;
		for (k = 0; k < lattice_game_get_n_players(game) && k < LATTICE_GAME_MAX_PLAYERS; k++)
			names[k] = lattice_gtk_chat_member_name(chat, lattice_game_get_player(game, k));
		names[k] = NULL;
		/* a throwaway card view to pop out from */
		v = game_view_new(chat->backend, game, names, FALSE);
		v->own_state = view_state_new();
		v->state = v->own_state;
		popout(v);
		g_object_ref_sink(v->root);
		g_object_unref(v->root);
		game_view_free(v);
		return g_object_get_data(G_OBJECT(game), WINDOW_KEY);
	}
	return NULL;
}
