/* lattice-game-cards.c - blackjack and Texas hold'em engines of LatticeGame
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Both games deal from the mental-poker deck (lattice-game-deck.c): a
 * fresh shuffle every hand, no dealer anyone has to trust.  Chips are
 * play money; every player starts with LATTICE_CARDS_START_CHIPS.
 *
 * Blackjack (1 to 6 players against a dealer that plays by fixed rules,
 * so no player is the house):
 *   bet {"hand", "amount"}   every seat at the start of a hand, 10..500
 *   hit / stand / double {"hand"}   the seat to play
 * Cards are dealt face up, the dealer's second card face down until the
 * players are done.  The dealer draws to 17 and stands on every 17.
 * A two-card 21 pays 3:2.  No splits, no insurance; the dealer does not
 * peek, so a dealer blackjack also takes doubled bets.
 *
 * Texas hold'em (2 to 6 players, no limit, blinds 10/20):
 *   fold / check / call / allin {"hand"}, raise {"hand", "to"}   the seat to act
 * Hole cards are private (each player reads theirs with everyone else's
 * keys); the board is public; at showdown each remaining player opens
 * their own cards.  Side pots follow the contributions.  A raise of any
 * size reopens the betting (a simplification of the full-raise rule).
 *
 * Both:
 *   resign  leave the table (forfeits chips; a hand under way is void)
 *   void    {"hand"}  a dealt-in player's client cannot go on: the hand
 *           is abandoned and every bet goes back
 *
 * Automatic steps (a bust, the next seat, the dealer's draws, the next
 * street, the showdown) run in settle(), which needs opened cards; while
 * one is being computed the replay waits (LATTICE_GAME_APPLY_WAIT), so
 * every client applies the same actions to the same state.
 */

#include "lattice.h"
#include "game/lattice-game-deck-private.h"

#include <string.h>

#define MAX_SEATS     LATTICE_GAME_MAX_PLAYERS
#define MAX_HAND      (12)
#define BJ_MIN_BET    (10)
#define BJ_MAX_BET    (500)
#define SMALL_BLIND   (10)
#define BIG_BLIND     (20)

typedef enum
{
	PH_BETTING,     /* blackjack: waiting for bets */
	PH_DECK,        /* shuffling and locking */
	PH_DEALING,     /* waiting for the keys of dealt cards */
	PH_PLAY,        /* a player's turn */
	PH_DEALER,      /* blackjack: the dealer draws */
	PH_SHOWDOWN     /* hold'em: opening the remaining hands */
} Phase;

typedef enum
{
	SETTLE_DONE,
	SETTLE_COMPUTING,   /* an opened card is being computed */
	SETTLE_ACTION       /* waiting for somebody's action */
} Settle;

typedef struct
{
	LatticeGameKind kind;
	guint           n;
	guint           chips[MAX_SEATS];
	gboolean        gone[MAX_SEATS];
	guint           hand_no;
	Phase           phase;
	LatticeDeck     deck;
	LatticeDeck     prev;
	gboolean        in_hand[MAX_SEATS];
	gint            cards[MAX_SEATS][MAX_HAND];
	guint           n_cards[MAX_SEATS];
	gint            table[MAX_HAND];
	guint           n_table;
	guint           bet[MAX_SEATS];
	guint           total[MAX_SEATS];
	gboolean        folded[MAX_SEATS];
	gboolean        acted[MAX_SEATS];
	gboolean        allin[MAX_SEATS];
	gboolean        done[MAX_SEATS];
	gboolean        doubled[MAX_SEATS];
	gint            to_act;
	guint           current_bet;
	guint           min_raise;
	gint            button;
	guint           street;
	gchar          *note[MAX_SEATS];
	gchar          *last_hand;
	gchar          *warning;
} CardState;

static void start_hand(LatticeGame *game, CardState *s);

/* ── Helpers ─────────────────────────────────────────────────────────── */

static void
set_note(
	CardState   *s,
	guint        seat,
	const gchar *text
){
	g_free(s->note[seat]);
	s->note[seat] = g_strdup(text);
}

/*
 * card_value:
 *
 * The value of a face-up position, or NONE with @pending when it is
 * being computed.  A deal whose keys do not open is reported in
 * @broken.
 */
static gint
card_value(
	LatticeGame *game,
	CardState   *s,
	gint         pos,
	gboolean    *pending,
	gboolean    *broken
){
	gboolean p;
	gboolean b;
	gint card;

	card = lattice_deck_card(game, &s->deck, (guint)pos, &p, &b);
	if (p && pending != NULL)
		*pending = TRUE;
	if (b && broken != NULL)
		*broken = TRUE;
	return card;
}

/*
 * hand_values:
 *
 * The cards behind positions @pos (count @n) into @out; FALSE when one
 * is not known yet (keys missing or still computing: @pending).
 */
static gboolean
hand_values(
	LatticeGame *game,
	CardState   *s,
	const gint  *pos,
	guint        n,
	gint        *out,
	gboolean    *pending,
	gboolean    *broken
){
	guint i;
	gboolean all;

	all = TRUE;
	for (i = 0; i < n; i++)
	{
		out[i] = card_value(game, s, pos[i], pending, broken);
		if (out[i] == LATTICE_CARD_NONE)
			all = FALSE;
	}
	return all;
}

static gchar *
join_names(
	LatticeGame *game,
	const gint  *pos,
	guint        n,
	CardState   *s
){
	GString *out;
	guint i;

	out = g_string_new(NULL);
	for (i = 0; i < n; i++)
	{
		g_autofree gchar *name = lattice_card_name(card_value(game, s, pos[i], NULL, NULL));

		g_string_append_printf(out, "%s%s", i == 0 ? "" : " ", name);
	}
	return g_string_free(out, FALSE);
}

/* The next seat after @from (cyclic) for which @pred holds, or -1. */
static gint
next_seat(
	CardState *s,
	gint       from,
	gboolean (*pred)(CardState *s, guint seat)
){
	guint k;

	for (k = 1; k <= s->n; k++)
	{
		guint seat;

		seat = (guint)((from + (gint)k + (gint)s->n) % (gint)s->n);
		if (pred(s, seat))
			return (gint)seat;
	}
	return -1;
}

static gboolean
is_in_hand(
	CardState *s,
	guint      seat
){
	return s->in_hand[seat];
}

/* still deciding: in the hand, not folded, chips behind */
static gboolean
is_active(
	CardState *s,
	guint      seat
){
	return s->in_hand[seat] && !s->folded[seat] && !s->allin[seat];
}

static gboolean
is_seated(
	CardState *s,
	guint      seat
){
	return !s->gone[seat] && s->chips[seat] > 0;
}

static guint
count(
	CardState *s,
	gboolean (*pred)(CardState *s, guint seat)
){
	guint seat;
	guint c;

	c = 0;
	for (seat = 0; seat < s->n; seat++)
		if (pred(s, seat))
			c++;
	return c;
}

static gboolean
is_contender(
	CardState *s,
	guint      seat
){
	return s->in_hand[seat] && !s->folded[seat];
}

/* ── Hand lifecycle ──────────────────────────────────────────────────── */

/* Gives every bet back and moves to the next hand. */
static void
void_hand(
	LatticeGame *game,
	CardState   *s,
	const gchar *why
){
	guint seat;

	for (seat = 0; seat < s->n; seat++)
	{
		if (!s->in_hand[seat])
			continue;
		s->chips[seat] += s->kind == LATTICE_GAME_KIND_BLACKJACK ? s->bet[seat] : s->total[seat];
		s->bet[seat] = 0;
		s->total[seat] = 0;
	}
	s->deck.void_ = TRUE;
	g_free(s->last_hand);
	s->last_hand = g_strdup_printf("Hand %u was void: %s", s->hand_no, why);
	start_hand(game, s);
}

static void
start_deck(
	CardState *s
){
	guint seats[MAX_SEATS];
	guint n;
	guint seat;

	n = 0;
	for (seat = 0; seat < s->n; seat++)
		if (s->in_hand[seat])
			seats[n++] = seat;
	lattice_deck_init(&s->deck, s->hand_no, seats, n);
	s->phase = PH_DECK;
}

/* Posts up to @amount from @seat into the pot (all-in when short). */
static void
post(
	CardState *s,
	guint      seat,
	guint      amount
){
	amount = MIN(amount, s->chips[seat]);
	s->chips[seat] -= amount;
	s->bet[seat] += amount;
	s->total[seat] += amount;
	if (s->chips[seat] == 0)
		s->allin[seat] = TRUE;
}

/*
 * start_hand:
 *
 * The next hand: the previous deck kept for its audit, every seat
 * reset, and either the betting (blackjack) or the blinds (hold'em).
 * Too few players with chips ends the game.
 */
static void
start_hand(
	LatticeGame *game,
	CardState   *s
){
	guint seat;
	guint seated;

	lattice_deck_clear(&s->prev);
	s->prev = s->deck;
	memset(&s->deck, 0, sizeof(s->deck));
	s->hand_no++;
	s->n_table = 0;
	s->street = 0;
	s->current_bet = 0;
	s->min_raise = BIG_BLIND;
	s->to_act = -1;
	for (seat = 0; seat < s->n; seat++)
	{
		if (s->kind == LATTICE_GAME_KIND_BLACKJACK && s->chips[seat] < BJ_MIN_BET)
			s->gone[seat] = TRUE;
		s->in_hand[seat] = is_seated(s, seat);
		s->n_cards[seat] = 0;
		s->bet[seat] = 0;
		s->total[seat] = 0;
		s->folded[seat] = FALSE;
		s->acted[seat] = FALSE;
		s->allin[seat] = FALSE;
		s->done[seat] = FALSE;
		s->doubled[seat] = FALSE;
	}

	seated = count(s, is_in_hand);
	if (s->kind == LATTICE_GAME_KIND_BLACKJACK)
	{
		if (seated == 0)
		{
			lattice_game_finish_internal(game, LATTICE_GAME_STATUS_FINISHED, "Everyone is out of chips");
			return;
		}
		s->phase = PH_BETTING;
		return;
	}

	/* hold'em */
	if (seated < 2)
	{
		g_autofree gchar *text = NULL;
		gint winner;

		winner = next_seat(s, -1, is_seated);
		if (winner < 0)
			text = g_strdup("Nobody has chips left");
		else
		{
			g_autofree gchar *wins = lattice_game_wins_internal(game, (guint)winner);

			text = lattice_game_sentence_internal(g_strdup_printf("%s the table", wins));
		}
		lattice_game_finish_internal(game, LATTICE_GAME_STATUS_FINISHED, text);
		return;
	}
	s->button = (s->hand_no == 1 && s->in_hand[0]) ? 0 : next_seat(s, s->button, is_in_hand);
	{
		gint sb;
		gint bb;

		/* heads-up the button posts the small blind */
		sb = seated == 2 ? s->button : next_seat(s, s->button, is_in_hand);
		bb = next_seat(s, sb, is_in_hand);
		post(s, (guint)sb, SMALL_BLIND);
		post(s, (guint)bb, BIG_BLIND);
		s->current_bet = MAX(s->bet[sb], s->bet[bb]);
		s->current_bet = MAX(s->current_bet, BIG_BLIND);
	}
	start_deck(s);
}

/* ── Blackjack ───────────────────────────────────────────────────────── */

static gboolean
bj_waiting(
	CardState *s,
	guint      seat
){
	return s->in_hand[seat] && !s->done[seat];
}

/*
 * bj_resolve:
 *
 * Pays every seat against the dealer's final hand, writes the notes and
 * the hand's summary, and starts the next hand.
 */
static void
bj_resolve(
	LatticeGame *game,
	CardState   *s,
	const gint  *dealer,
	guint        n_dealer
){
	GString *summary;
	guint dv;
	gboolean dealer_bj;
	guint seat;
	g_autofree gchar *dealer_cards = NULL;

	dv = lattice_blackjack_hand_value(dealer, n_dealer, NULL);
	dealer_bj = n_dealer == 2 && dv == 21;
	dealer_cards = join_names(game, s->table, s->n_table, s);
	summary = g_string_new(NULL);
	g_string_append_printf(summary, "Hand %u: dealer %s (%u%s)", s->hand_no, dealer_cards, dv,
	                       dv > 21 ? ", bust" : dealer_bj ? ", blackjack" : "");

	for (seat = 0; seat < s->n; seat++)
	{
		gint cards[MAX_HAND];
		guint pv;
		guint bet;
		gboolean player_bj;
		g_autofree gchar *who = NULL;
		g_autofree gchar *note = NULL;

		if (!s->in_hand[seat])
			continue;
		hand_values(game, s, s->cards[seat], s->n_cards[seat], cards, NULL, NULL);
		pv = lattice_blackjack_hand_value(cards, s->n_cards[seat], NULL);
		bet = s->bet[seat];
		player_bj = s->n_cards[seat] == 2 && pv == 21;
		if (pv > 21)
			note = g_strdup_printf("bust, lost %u", bet);
		else if (player_bj && dealer_bj)
		{
			s->chips[seat] += bet;
			note = g_strdup("push");
		}
		else if (player_bj)
		{
			s->chips[seat] += bet + bet * 3 / 2;
			note = g_strdup_printf("blackjack, won %u", bet * 3 / 2);
		}
		else if (dealer_bj)
			note = g_strdup_printf("lost %u", bet);
		else if (dv > 21 || pv > dv)
		{
			s->chips[seat] += 2 * bet;
			note = g_strdup_printf("won %u", bet);
		}
		else if (pv == dv)
		{
			s->chips[seat] += bet;
			note = g_strdup("push");
		}
		else
			note = g_strdup_printf("lost %u", bet);
		set_note(s, seat, note);
		who = lattice_game_seat_name_internal(game, seat);
		g_string_append_printf(summary, "; %s %s", who, note);
	}
	g_free(s->last_hand);
	s->last_hand = g_string_free(summary, FALSE);
	start_hand(game, s);
}

static Settle
bj_settle(
	LatticeGame *game,
	CardState   *s
){
	for (;;)
	{
		gboolean pending;
		gboolean broken;

		pending = FALSE;
		broken = FALSE;
		if (s->phase == PH_DECK)
		{
			guint seat;
			guint round;

			if (!lattice_deck_ready(&s->deck))
				return SETTLE_ACTION;
			/* two rounds, players first, the dealer's second card down */
			for (round = 0; round < 2; round++)
			{
				for (seat = 0; seat < s->n; seat++)
					if (s->in_hand[seat])
						s->cards[seat][s->n_cards[seat]++] =
							lattice_deck_deal(&s->deck, LATTICE_DECK_POS_PUBLIC, -1);
				s->table[s->n_table++] = lattice_deck_deal(&s->deck, round == 0
				                                           ? LATTICE_DECK_POS_PUBLIC : LATTICE_DECK_POS_HIDDEN, -1);
			}
			s->phase = PH_PLAY;
			s->to_act = next_seat(s, -1, bj_waiting);
			continue;
		}
		if (s->phase == PH_PLAY)
		{
			gint cards[MAX_HAND];
			guint seat;
			guint v;

			if (s->to_act < 0)
			{
				s->phase = PH_DEALER;
				lattice_deck_open(&s->deck, (guint)s->table[1]);
				continue;
			}
			seat = (guint)s->to_act;
			if (!hand_values(game, s, s->cards[seat], s->n_cards[seat], cards, &pending, &broken))
			{
				if (broken)
				{
					void_hand(game, s, "a card did not open");
					return SETTLE_DONE;
				}
				return pending ? SETTLE_COMPUTING : SETTLE_ACTION;
			}
			v = lattice_blackjack_hand_value(cards, s->n_cards[seat], NULL);
			if (v >= 21 || (s->doubled[seat] && s->n_cards[seat] >= 3))
				s->done[seat] = TRUE;
			if (!s->done[seat])
				return SETTLE_ACTION;
			s->to_act = next_seat(s, s->to_act, bj_waiting);
			if (s->to_act <= (gint)seat)
				s->to_act = -1;
			continue;
		}
		if (s->phase == PH_DEALER)
		{
			gint dealer[MAX_HAND];
			guint seat;
			gboolean anyone;

			if (!hand_values(game, s, s->table, s->n_table, dealer, &pending, &broken))
			{
				if (broken)
				{
					void_hand(game, s, "a card did not open");
					return SETTLE_DONE;
				}
				return pending ? SETTLE_COMPUTING : SETTLE_ACTION;
			}
			/* the dealer draws only when a player is still standing */
			anyone = FALSE;
			for (seat = 0; seat < s->n; seat++)
			{
				gint cards[MAX_HAND];

				if (!s->in_hand[seat])
					continue;
				hand_values(game, s, s->cards[seat], s->n_cards[seat], cards, NULL, NULL);
				if (lattice_blackjack_hand_value(cards, s->n_cards[seat], NULL) <= 21)
					anyone = TRUE;
			}
			if (anyone && lattice_blackjack_hand_value(dealer, s->n_table, NULL) < 17 && s->n_table < MAX_HAND)
			{
				s->table[s->n_table++] = lattice_deck_deal(&s->deck, LATTICE_DECK_POS_PUBLIC, -1);
				continue;
			}
			bj_resolve(game, s, dealer, s->n_table);
			continue;
		}
		return SETTLE_ACTION;
	}
}

static LatticeGameApply
bj_apply(
	LatticeGame *game,
	CardState   *s,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	if (g_strcmp0(action, "bet") == 0)
	{
		guint amount;
		guint k;
		gboolean all;

		if (s->phase != PH_BETTING || !s->in_hand[seat] || s->bet[seat] > 0)
			return LATTICE_GAME_APPLY_REJECT;
		if (!lattice_game_json_uint(content, "amount", BJ_MAX_BET, &amount)
		    || amount < BJ_MIN_BET || amount > s->chips[seat])
			return LATTICE_GAME_APPLY_REJECT;
		s->chips[seat] -= amount;
		s->bet[seat] = amount;
		set_note(s, seat, NULL);
		all = TRUE;
		for (k = 0; k < s->n; k++)
			all = all && (!s->in_hand[k] || s->bet[k] > 0);
		if (all)
			start_deck(s);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (s->phase != PH_PLAY || (gint)seat != s->to_act || s->done[seat])
		return LATTICE_GAME_APPLY_REJECT;
	if (g_strcmp0(action, "stand") == 0)
	{
		s->done[seat] = TRUE;
		s->to_act = next_seat(s, s->to_act, bj_waiting);
		if (s->to_act <= (gint)seat)
			s->to_act = -1;
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "hit") == 0 || g_strcmp0(action, "double") == 0)
	{
		gint cards[MAX_HAND];

		/* the hand so far must be known (settle stops on it otherwise) */
		if (!hand_values(game, s, s->cards[seat], s->n_cards[seat], cards, NULL, NULL)
		    || s->n_cards[seat] >= MAX_HAND)
			return LATTICE_GAME_APPLY_REJECT;
		if (g_strcmp0(action, "double") == 0)
		{
			if (s->n_cards[seat] != 2 || s->chips[seat] < s->bet[seat])
				return LATTICE_GAME_APPLY_REJECT;
			s->chips[seat] -= s->bet[seat];
			s->bet[seat] *= 2;
			s->doubled[seat] = TRUE;
		}
		s->cards[seat][s->n_cards[seat]++] = lattice_deck_deal(&s->deck, LATTICE_DECK_POS_PUBLIC, -1);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	return LATTICE_GAME_APPLY_REJECT;
}

/* ── Hold'em ─────────────────────────────────────────────────────────── */

/*
 * award:
 *
 * Splits the pot into side pots by contribution and gives each to the
 * best eligible hand (@scores: 0 for folded seats); odd chips go to the
 * first winner after the button.  A level nobody still in the hand
 * reached goes back to whoever put it in.
 */
static void
award(
	LatticeGame   *game,
	CardState     *s,
	const guint32 *scores,
	GString       *summary
){
	guint won[MAX_SEATS];
	guint prev;
	guint seat;

	memset(won, 0, sizeof(won));
	prev = 0;
	for (;;)
	{
		guint level;
		guint pot;
		guint32 best;
		guint n_winners;
		guint share;
		guint odd;
		guint k;

		/* the next contribution level above @prev */
		level = G_MAXUINT;
		for (seat = 0; seat < s->n; seat++)
			if (s->in_hand[seat] && s->total[seat] > prev && s->total[seat] < level)
				level = s->total[seat];
		if (level == G_MAXUINT)
			break;
		pot = 0;
		for (seat = 0; seat < s->n; seat++)
			if (s->in_hand[seat])
				pot += MIN(s->total[seat], level) - MIN(s->total[seat], prev);

		best = 0;
		for (seat = 0; seat < s->n; seat++)
			if (is_contender(s, seat) && s->total[seat] >= level && scores[seat] > best)
				best = scores[seat];
		n_winners = 0;
		for (seat = 0; seat < s->n; seat++)
			if (is_contender(s, seat) && s->total[seat] >= level && scores[seat] == best)
				n_winners++;
		if (n_winners == 0)
		{
			/* uncalled: back to those who put it in */
			for (seat = 0; seat < s->n; seat++)
				if (s->in_hand[seat] && s->total[seat] >= level)
					won[seat] += level - prev;
			prev = level;
			continue;
		}
		share = pot / n_winners;
		odd = pot % n_winners;
		for (k = 1; k <= s->n; k++)
		{
			seat = (guint)((s->button + (gint)k) % (gint)s->n);
			if (is_contender(s, seat) && s->total[seat] >= level && scores[seat] == best)
			{
				won[seat] += share + odd;
				odd = 0;
			}
		}
		prev = level;
	}

	for (seat = 0; seat < s->n; seat++)
	{
		g_autofree gchar *who = NULL;
		g_autofree gchar *note = NULL;

		if (!s->in_hand[seat])
			continue;
		s->chips[seat] += won[seat];
		if (won[seat] > s->total[seat])
		{
			if (scores[seat] > 1)
				note = g_strdup_printf("won %u with %s", won[seat],
				                       lattice_poker_hand_name(lattice_poker_score_hand(scores[seat])));
			else
				note = g_strdup_printf("won %u", won[seat]);
			who = lattice_game_seat_name_internal(game, seat);
			g_string_append_printf(summary, "; %s %s", who, note);
		}
		else if (s->folded[seat])
			note = g_strdup("folded");
		else if (won[seat] == s->total[seat])
			note = g_strdup("split");
		else
			note = g_strdup_printf("lost %u", s->total[seat] - won[seat]);
		set_note(s, seat, note);
		if (s->chips[seat] == 0)
		{
			g_autofree gchar *out = g_strdup_printf("%s, out of chips", note);

			set_note(s, seat, out);
		}
	}
}

/* Everyone but one folded: they take it without showing. */
static void
poker_win_uncontested(
	LatticeGame *game,
	CardState   *s
){
	guint32 scores[MAX_SEATS];
	GString *summary;
	guint seat;

	memset(scores, 0, sizeof(scores));
	for (seat = 0; seat < s->n; seat++)
		if (is_contender(s, seat))
			scores[seat] = 1;
	summary = g_string_new(NULL);
	g_string_append_printf(summary, "Hand %u", s->hand_no);
	award(game, s, scores, summary);
	g_free(s->last_hand);
	s->last_hand = g_string_free(summary, FALSE);
	start_hand(game, s);
}

/* The betting round is over: every active player matched or acted. */
static gboolean
street_complete(
	CardState *s
){
	guint seat;

	for (seat = 0; seat < s->n; seat++)
	{
		if (!is_active(s, seat))
			continue;
		if (!s->acted[seat] || s->bet[seat] != s->current_bet)
			return FALSE;
	}
	/* a lone active player facing no bet has nothing to decide */
	return TRUE;
}

/* Deals the board cards of @street (flop 3, turn 1, river 1). */
static void
deal_board(
	CardState *s
){
	guint k;
	guint n;

	n = s->street == 1 ? 3 : 1;
	for (k = 0; k < n && s->n_table < 5; k++)
		s->table[s->n_table++] = lattice_deck_deal(&s->deck, LATTICE_DECK_POS_PUBLIC, -1);
}

static void
begin_betting(
	CardState *s
){
	guint seat;

	for (seat = 0; seat < s->n; seat++)
		s->acted[seat] = FALSE;
	if (s->street == 0)
	{
		gint sb;
		gint bb;

		/* preflop: after the big blind (heads-up the button acts first) */
		sb = count(s, is_in_hand) == 2 ? s->button : next_seat(s, s->button, is_in_hand);
		bb = next_seat(s, sb, is_in_hand);
		s->to_act = next_seat(s, bb, is_active);
	}
	else
	{
		for (seat = 0; seat < s->n; seat++)
			s->bet[seat] = 0;
		s->current_bet = 0;
		s->min_raise = BIG_BLIND;
		s->to_act = next_seat(s, s->button, is_active);
	}
	s->phase = PH_PLAY;

	/* nobody left to bet against: run the board out (a lone player
	 * still facing a bigger all-in must call or fold first) */
	if (count(s, is_active) == 0
	    || (count(s, is_active) == 1 && s->to_act >= 0 && s->bet[s->to_act] >= s->current_bet))
	{
		for (seat = 0; seat < s->n; seat++)
			s->acted[seat] = TRUE;
		s->to_act = -1;
	}
}

static Settle
poker_showdown(
	LatticeGame *game,
	CardState   *s
){
	guint32 scores[MAX_SEATS];
	gint board[5];
	GString *summary;
	gboolean pending;
	gboolean broken;
	guint seat;

	pending = FALSE;
	broken = FALSE;
	memset(scores, 0, sizeof(scores));
	if (!hand_values(game, s, s->table, s->n_table, board, &pending, &broken))
		goto blocked;
	summary = g_string_new(NULL);
	for (seat = 0; seat < s->n; seat++)
	{
		gint seven[7];
		guint k;

		if (!is_contender(s, seat))
			continue;
		if (!hand_values(game, s, s->cards[seat], s->n_cards[seat], seven, &pending, &broken))
		{
			g_string_free(summary, TRUE);
			goto blocked;
		}
		for (k = 0; k < s->n_table; k++)
			seven[s->n_cards[seat] + k] = board[k];
		scores[seat] = lattice_poker_evaluate(seven, s->n_cards[seat] + s->n_table);
	}
	{
		g_autofree gchar *cards = join_names(game, s->table, s->n_table, s);

		g_string_append_printf(summary, "Hand %u: board %s", s->hand_no, cards);
	}
	for (seat = 0; seat < s->n; seat++)
	{
		g_autofree gchar *who = NULL;
		g_autofree gchar *cards = NULL;

		if (!is_contender(s, seat))
			continue;
		who = lattice_game_seat_name_internal(game, seat);
		cards = join_names(game, s->cards[seat], s->n_cards[seat], s);
		g_string_append_printf(summary, "; %s showed %s", who, cards);
	}
	award(game, s, scores, summary);
	g_free(s->last_hand);
	s->last_hand = g_string_free(summary, FALSE);
	start_hand(game, s);
	return SETTLE_DONE;

blocked:
	if (broken)
	{
		void_hand(game, s, "a card did not open");
		return SETTLE_DONE;
	}
	return pending ? SETTLE_COMPUTING : SETTLE_ACTION;
}

static Settle
poker_settle(
	LatticeGame *game,
	CardState   *s
){
	for (;;)
	{
		if (s->phase == PH_DECK)
		{
			guint round;
			gint seat;

			if (!lattice_deck_ready(&s->deck))
				return SETTLE_ACTION;
			/* two hole cards each, starting after the button */
			for (round = 0; round < 2; round++)
			{
				seat = s->button;
				do
				{
					seat = next_seat(s, seat, is_in_hand);
					s->cards[seat][s->n_cards[seat]++] =
						lattice_deck_deal(&s->deck, LATTICE_DECK_POS_PRIVATE, seat);
				} while (seat != s->button);
			}
			s->phase = PH_DEALING;
			continue;
		}
		if (s->phase == PH_DEALING)
		{
			if (!lattice_deck_all_keys_in(&s->deck))
				return SETTLE_ACTION;
			begin_betting(s);
			continue;
		}
		if (s->phase == PH_PLAY)
		{
			if (count(s, is_contender) == 1)
			{
				poker_win_uncontested(game, s);
				return SETTLE_DONE;
			}
			if (!street_complete(s) && count(s, is_active) > 0 && s->to_act >= 0)
				return SETTLE_ACTION;
			/* next street, or the showdown after the river */
			s->street++;
			if (s->street > 3)
			{
				guint seat;
				guint k;

				for (seat = 0; seat < s->n; seat++)
					if (is_contender(s, seat))
						for (k = 0; k < s->n_cards[seat]; k++)
							lattice_deck_open(&s->deck, (guint)s->cards[seat][k]);
				s->phase = PH_SHOWDOWN;
				continue;
			}
			deal_board(s);
			s->phase = PH_DEALING;
			continue;
		}
		if (s->phase == PH_SHOWDOWN)
		{
			if (!lattice_deck_all_keys_in(&s->deck))
				return SETTLE_ACTION;
			return poker_showdown(game, s);
		}
		return SETTLE_ACTION;
	}
}

static LatticeGameApply
poker_apply(
	LatticeGame *game,
	CardState   *s,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	guint owe;

	if (s->phase != PH_PLAY || (gint)seat != s->to_act || !is_active(s, seat))
		return LATTICE_GAME_APPLY_REJECT;
	owe = s->current_bet - s->bet[seat];

	if (g_strcmp0(action, "fold") == 0)
		s->folded[seat] = TRUE;
	else if (g_strcmp0(action, "check") == 0)
	{
		if (owe != 0)
			return LATTICE_GAME_APPLY_REJECT;
	}
	else if (g_strcmp0(action, "call") == 0)
	{
		if (owe == 0)
			return LATTICE_GAME_APPLY_REJECT;
		post(s, seat, owe);
	}
	else if (g_strcmp0(action, "raise") == 0 || g_strcmp0(action, "allin") == 0)
	{
		guint to;
		guint k;

		if (g_strcmp0(action, "allin") == 0)
			to = s->bet[seat] + s->chips[seat];
		else
		{
			if (!lattice_game_json_uint(content, "to", G_MAXINT, &to))
				return LATTICE_GAME_APPLY_REJECT;
			/* a full raise, unless it puts every chip in */
			if (to <= s->current_bet || to - s->bet[seat] > s->chips[seat]
			    || (to < s->current_bet + s->min_raise && to - s->bet[seat] != s->chips[seat]))
				return LATTICE_GAME_APPLY_REJECT;
		}
		if (to == 0 || to - s->bet[seat] > s->chips[seat])
			return LATTICE_GAME_APPLY_REJECT;
		post(s, seat, to - s->bet[seat]);
		if (to > s->current_bet)
		{
			s->min_raise = MAX(s->min_raise, to - s->current_bet);
			s->current_bet = to;
			for (k = 0; k < s->n; k++)
				s->acted[k] = FALSE;
		}
	}
	else
		return LATTICE_GAME_APPLY_REJECT;

	s->acted[seat] = TRUE;
	s->to_act = next_seat(s, (gint)seat, is_active);
	return LATTICE_GAME_APPLY_ACCEPT;
}

/* ── Engine ──────────────────────────────────────────────────────────── */

static gpointer
cards_state_new_kind(
	LatticeGame     *game,
	LatticeGameKind  kind
){
	CardState *s;
	guint seat;

	s = g_new0(CardState, 1);
	s->kind = kind;
	s->n = lattice_game_get_n_players(game);
	s->to_act = -1;
	s->button = 0;
	for (seat = 0; seat < s->n; seat++)
		s->chips[seat] = LATTICE_CARDS_START_CHIPS;
	return s;
}

static gpointer
bj_state_new(
	LatticeGame *game
){
	return cards_state_new_kind(game, LATTICE_GAME_KIND_BLACKJACK);
}

static gpointer
poker_state_new(
	LatticeGame *game
){
	return cards_state_new_kind(game, LATTICE_GAME_KIND_POKER);
}

static void
cards_state_free(
	gpointer state
){
	CardState *s;
	guint seat;

	s = state;
	lattice_deck_clear(&s->deck);
	lattice_deck_clear(&s->prev);
	for (seat = 0; seat < MAX_SEATS; seat++)
		g_free(s->note[seat]);
	g_free(s->last_hand);
	g_free(s->warning);
	g_free(s);
}

static void
cards_begin(
	LatticeGame *game,
	gpointer     state
){
	start_hand(game, state);
}

static Settle
settle_any(
	LatticeGame *game,
	CardState   *s
){
	if (lattice_game_get_status(game) != LATTICE_GAME_STATUS_PLAYING)
		return SETTLE_DONE;
	return s->kind == LATTICE_GAME_KIND_BLACKJACK ? bj_settle(game, s) : poker_settle(game, s);
}

static void
cards_settle(
	LatticeGame *game,
	gpointer     state
){
	CardState *s;
	guint pos;

	s = state;
	settle_any(game, s);

	/* start opening every card whose keys are all in, face up or our
	 * own, so it is ready before anyone draws it */
	for (pos = 0; pos < s->deck.next && lattice_deck_ready(&s->deck); pos++)
		lattice_deck_own_card(game, &s->deck, pos);

	/* and check the previous deal as soon as its keys are shown */
	for (pos = 0; pos < s->prev.n; pos++)
		lattice_deck_audit_verdict(game, &s->prev, pos);
}

static LatticeGameApply
cards_apply(
	LatticeGame *game,
	gpointer     state,
	guint        seat,
	const gchar *action,
	JsonObject  *content
){
	CardState *s;
	guint hand;

	s = state;

	/* every automatic step first, for every action: otherwise a client
	 * that settled a hand sooner would judge the action in a different
	 * state from one that settles it now */
	if (settle_any(game, s) == SETTLE_COMPUTING)
		return LATTICE_GAME_APPLY_WAIT;

	/* the previous hand's audit may arrive after the next hand began,
	 * or after the game ended */
	if (g_strcmp0(action, "audit") == 0)
	{
		if (!lattice_game_json_uint(content, "hand", G_MAXINT, &hand))
			return LATTICE_GAME_APPLY_REJECT;
		if (hand == s->prev.hand && s->prev.n > 0)
			return lattice_deck_apply(game, &s->prev, seat, action, content);
		return LATTICE_GAME_APPLY_REJECT;
	}
	if (lattice_game_get_status(game) != LATTICE_GAME_STATUS_PLAYING)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "resign") == 0)
	{
		g_autofree gchar *who = lattice_game_seat_name_internal(game, seat);
		g_autofree gchar *why = g_strdup_printf("%s left the table", who);

		if (s->gone[seat])
			return LATTICE_GAME_APPLY_REJECT;
		s->gone[seat] = TRUE;
		set_note(s, seat, "left");
		/* a hand already being dealt needs the player's keys: void it */
		if (s->in_hand[seat] && s->phase != PH_BETTING)
		{
			s->in_hand[seat] = FALSE;
			void_hand(game, s, why);
		}
		else
		{
			s->chips[seat] += s->bet[seat];
			s->bet[seat] = 0;
			s->in_hand[seat] = FALSE;
			if (s->phase == PH_BETTING && s->kind == LATTICE_GAME_KIND_BLACKJACK)
			{
				guint k;
				gboolean all;
				guint left;

				all = TRUE;
				left = 0;
				for (k = 0; k < s->n; k++)
				{
					all = all && (!s->in_hand[k] || s->bet[k] > 0);
					left += s->in_hand[k] ? 1 : 0;
				}
				if (left == 0)
					start_hand(game, s);
				else if (all)
					start_deck(s);
			}
		}
		s->chips[seat] = 0;
		return LATTICE_GAME_APPLY_ACCEPT;
	}

	if (!lattice_game_json_uint(content, "hand", G_MAXINT, &hand) || hand != s->hand_no)
		return LATTICE_GAME_APPLY_REJECT;

	if (g_strcmp0(action, "void") == 0)
	{
		g_autofree gchar *who = NULL;
		g_autofree gchar *why = NULL;

		if (lattice_deck_participant(&s->deck, seat) < 0 || s->phase == PH_BETTING)
			return LATTICE_GAME_APPLY_REJECT;
		who = lattice_game_seat_name_internal(game, seat);
		why = g_strdup_printf("%s could not go on", who);
		void_hand(game, s, why);
		return LATTICE_GAME_APPLY_ACCEPT;
	}
	if (g_strcmp0(action, "shuffle") == 0 || g_strcmp0(action, "lock") == 0 || g_strcmp0(action, "keys") == 0)
		return lattice_deck_apply(game, &s->deck, seat, action, content);

	return s->kind == LATTICE_GAME_KIND_BLACKJACK
	       ? bj_apply(game, s, seat, action, content)
	       : poker_apply(game, s, seat, action, content);
}

static void
cards_duties(
	LatticeGame *game,
	gpointer     state
){
	CardState *s;

	s = state;
	if (s->prev.n > 0)
		lattice_deck_duties(game, &s->prev, TRUE);
	if (lattice_game_get_status(game) != LATTICE_GAME_STATUS_PLAYING)
		return;
	if (lattice_deck_keys_lost(game, &s->deck))
	{
		if (lattice_game_claim_duty_internal(game, "void"))
		{
			JsonObject *content;

			content = json_object_new();
			json_object_set_int_member(content, "hand", s->hand_no);
			json_object_set_string_member(content, "reason", "keys lost");
			lattice_game_emit_action_internal(game, "void", content,
			                                  "Lost the keys of this hand; it is void.", NULL);
		}
		return;
	}
	lattice_deck_duties(game, &s->deck, FALSE);
}

static gint
cards_turn(
	LatticeGame *game,
	gpointer     state
){
	CardState *s;

	s = state;
	return s->phase == PH_PLAY ? s->to_act : -1;
}

static gchar *
cards_status_text(
	LatticeGame *game,
	gpointer     state
){
	CardState *s;
	g_autofree gchar *who = NULL;
	gint waiting;

	s = state;
	switch (s->phase)
	{
	case PH_BETTING:
		return g_strdup_printf("Hand %u: place your bets", s->hand_no);
	case PH_DECK:
		waiting = lattice_deck_waiting_on(&s->deck);
		who = waiting >= 0 ? lattice_game_seat_name_internal(game, (guint)waiting) : g_strdup("?");
		return g_strdup_printf("Hand %u: %s the deck (waiting on %s)", s->hand_no,
		                       s->deck.stage < s->deck.n ? "shuffling" : "locking", who);
	case PH_DEALING:
	case PH_SHOWDOWN:
		return g_strdup_printf("Hand %u: dealing", s->hand_no);
	case PH_DEALER:
		return g_strdup_printf("Hand %u: the dealer plays", s->hand_no);
	case PH_PLAY:
	default:
		if (s->to_act < 0)
			return g_strdup_printf("Hand %u", s->hand_no);
		who = lattice_game_seat_name_internal(game, (guint)s->to_act);
		if (s->to_act == lattice_game_get_own_seat(game) && lattice_deck_is_elsewhere(game, &s->deck))
			return g_strdup_printf("Hand %u: %s to play, with cards another session of yours holds", s->hand_no, who);
		if (s->kind == LATTICE_GAME_KIND_POKER)
		{
			guint pot;
			guint seat;

			pot = 0;
			for (seat = 0; seat < s->n; seat++)
				pot += s->total[seat];
			return g_strdup_printf("Hand %u: %s to act (pot %u, %u to call)", s->hand_no, who, pot,
			                       s->current_bet - s->bet[s->to_act]);
		}
		return g_strdup_printf("Hand %u: %s to play", s->hand_no, who);
	}
}

static gboolean
cards_busy(
	LatticeGame *game,
	gpointer     state
){
	CardState *s;

	s = state;
	return s->phase == PH_DECK || s->phase == PH_DEALING || s->phase == PH_SHOWDOWN || s->phase == PH_DEALER
	       || (s->phase == PH_PLAY && !lattice_deck_all_keys_in(&s->deck));
}

static const LatticeGameEngine blackjack_engine = {
	bj_state_new,
	cards_state_free,
	cards_begin,
	cards_apply,
	cards_duties,
	cards_turn,
	cards_status_text,
	cards_busy,
	cards_settle,
	lattice_deck_secrets_dup,
	lattice_deck_secrets_read,
	lattice_deck_secrets_free
};

static const LatticeGameEngine poker_engine = {
	poker_state_new,
	cards_state_free,
	cards_begin,
	cards_apply,
	cards_duties,
	cards_turn,
	cards_status_text,
	cards_busy,
	cards_settle,
	lattice_deck_secrets_dup,
	lattice_deck_secrets_read,
	lattice_deck_secrets_free
};

const LatticeGameEngine *
lattice_game_blackjack_engine(void)
{
	return &blackjack_engine;
}

const LatticeGameEngine *
lattice_game_poker_engine(void)
{
	return &poker_engine;
}

/* ── Public accessors ────────────────────────────────────────────────── */

static CardState *
card_state(
	LatticeGame *self
){
	CardState *s;

	s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_BLACKJACK);
	if (s == NULL)
		s = lattice_game_get_state_internal(self, LATTICE_GAME_KIND_POKER);
	return s;
}

/**
 * lattice_game_cards_get_hand_number:
 * @self: a blackjack or hold'em #LatticeGame
 *
 * Returns: the hand being played, from 1; 0 for other games
 */
guint
lattice_game_cards_get_hand_number(
	LatticeGame *self
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	return s != NULL ? s->hand_no : 0;
}

/**
 * lattice_game_cards_get_actions:
 * @self: a blackjack or hold'em #LatticeGame
 *
 * What this client's player may do now.  Empty while it is someone
 * else's turn, while cards are being dealt or opened, and for
 * spectators.
 *
 * Returns: a set of #LatticeCardAction
 */
LatticeCardAction
lattice_game_cards_get_actions(
	LatticeGame *self
){
	CardState *s;
	gint own;
	guint acts;

	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_CARD_ACTION_NONE);

	s = card_state(self);
	own = lattice_game_get_own_seat(self);
	if (s == NULL || own < 0 || lattice_game_get_status(self) != LATTICE_GAME_STATUS_PLAYING || s->gone[own])
		return LATTICE_CARD_ACTION_NONE;

	if (s->kind == LATTICE_GAME_KIND_BLACKJACK)
	{
		gint cards[MAX_HAND];

		if (s->phase == PH_BETTING && s->in_hand[own] && s->bet[own] == 0)
			return LATTICE_CARD_ACTION_RAISE;
		if (s->phase != PH_PLAY || s->to_act != own
		    || !hand_values(self, s, s->cards[own], s->n_cards[own], cards, NULL, NULL))
			return LATTICE_CARD_ACTION_NONE;
		acts = LATTICE_CARD_ACTION_HIT | LATTICE_CARD_ACTION_STAND;
		if (s->n_cards[own] == 2 && s->chips[own] >= s->bet[own])
			acts |= LATTICE_CARD_ACTION_DOUBLE;
		return (LatticeCardAction)acts;
	}

	if (s->phase != PH_PLAY || s->to_act != own || !is_active(s, (guint)own)
	    || !lattice_deck_all_keys_in(&s->deck))
		return LATTICE_CARD_ACTION_NONE;
	acts = LATTICE_CARD_ACTION_FOLD | LATTICE_CARD_ACTION_ALL_IN;
	if (s->current_bet == s->bet[own])
		acts |= LATTICE_CARD_ACTION_CHECK;
	else
		acts |= LATTICE_CARD_ACTION_CALL;
	if (s->bet[own] + s->chips[own] > s->current_bet)
		acts |= LATTICE_CARD_ACTION_RAISE;
	return (LatticeCardAction)acts;
}

/**
 * lattice_game_cards_act:
 * @self: a blackjack or hold'em #LatticeGame
 * @action: one action from lattice_game_cards_get_actions()
 * @amount: for %LATTICE_CARD_ACTION_RAISE: the bet (blackjack) or the
 *   total to raise to this round (hold'em); ignored otherwise
 * @error: return location for a #GError, or %NULL
 *
 * Sends an action of this client's player.  An action not allowed now,
 * or an amount out of range, fails with %LATTICE_ERROR_INVALID.
 *
 * Returns: %TRUE when the action was sent
 */
gboolean
lattice_game_cards_act(
	LatticeGame       *self,
	LatticeCardAction  action,
	guint              amount,
	GError           **error
){
	CardState *s;
	JsonObject *content;
	const gchar *name;
	g_autofree gchar *body = NULL;
	gint own;

	g_return_val_if_fail(LATTICE_IS_GAME(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	s = card_state(self);
	own = lattice_game_get_own_seat(self);
	if (s == NULL || own < 0 || (lattice_game_cards_get_actions(self) & action) == 0
	    || __builtin_popcount((guint)action) != 1)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "You cannot do that now");
		return FALSE;
	}
	content = json_object_new();
	json_object_set_int_member(content, "hand", s->hand_no);
	switch (action)
	{
	case LATTICE_CARD_ACTION_FOLD:   name = "fold";   body = g_strdup("Folded."); break;
	case LATTICE_CARD_ACTION_CHECK:  name = "check";  body = g_strdup("Checked."); break;
	case LATTICE_CARD_ACTION_CALL:   name = "call";   body = g_strdup("Called."); break;
	case LATTICE_CARD_ACTION_ALL_IN: name = "allin";  body = g_strdup("All in."); break;
	case LATTICE_CARD_ACTION_HIT:    name = "hit";    body = g_strdup("Hit."); break;
	case LATTICE_CARD_ACTION_STAND:  name = "stand";  body = g_strdup("Stood."); break;
	case LATTICE_CARD_ACTION_DOUBLE: name = "double"; body = g_strdup("Doubled."); break;
	case LATTICE_CARD_ACTION_RAISE:
		if (s->kind == LATTICE_GAME_KIND_BLACKJACK)
		{
			if (amount < BJ_MIN_BET || amount > BJ_MAX_BET || amount > s->chips[own])
				goto bad_amount;
			name = "bet";
			json_object_set_int_member(content, "amount", amount);
			body = g_strdup_printf("Bet %u.", amount);
		}
		else
		{
			if (amount <= s->current_bet || amount - s->bet[own] > s->chips[own]
			    || (amount < s->current_bet + s->min_raise && amount - s->bet[own] != s->chips[own]))
				goto bad_amount;
			name = "raise";
			json_object_set_int_member(content, "to", amount);
			body = g_strdup_printf("Raised to %u.", amount);
		}
		break;
	case LATTICE_CARD_ACTION_NONE:
	default:
		json_object_unref(content);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "You cannot do that now");
		return FALSE;
	}
	return lattice_game_emit_action_internal(self, name, content, body, error);

bad_amount:
	json_object_unref(content);
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "That amount is not allowed");
	return FALSE;
}

/**
 * lattice_game_cards_get_chips:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 *
 * Returns: the chips @seat has behind (not counting bets on the table)
 */
guint
lattice_game_cards_get_chips(
	LatticeGame *self,
	guint        seat
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	return (s != NULL && seat < s->n) ? s->chips[seat] : 0;
}

/**
 * lattice_game_cards_get_bet:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 *
 * Returns: @seat's wager this hand (blackjack) or bet this round
 *   (hold'em)
 */
guint
lattice_game_cards_get_bet(
	LatticeGame *self,
	guint        seat
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	return (s != NULL && seat < s->n) ? s->bet[seat] : 0;
}

/**
 * lattice_game_cards_get_n_cards:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 *
 * Returns: how many cards @seat holds this hand
 */
guint
lattice_game_cards_get_n_cards(
	LatticeGame *self,
	guint        seat
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	return (s != NULL && seat < s->n) ? s->n_cards[seat] : 0;
}

/**
 * lattice_game_cards_get_card:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 * @index: which of @seat's cards
 *
 * A card as this client sees it: face-up cards for everyone, a hold'em
 * player's own hole cards for that player only.
 *
 * Returns: the card (0..51), or %LATTICE_CARD_NONE while it is hidden
 *   or still being opened
 */
gint
lattice_game_cards_get_card(
	LatticeGame *self,
	guint        seat,
	guint        index
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_CARD_NONE);

	s = card_state(self);
	if (s == NULL || seat >= s->n || index >= s->n_cards[seat])
		return LATTICE_CARD_NONE;
	return lattice_deck_own_card(self, &s->deck, (guint)s->cards[seat][index]);
}

/**
 * lattice_game_cards_dup_seat_note:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 *
 * Returns: (transfer full) (nullable): how @seat's last hand ended
 *   ("won 40", "bust, lost 10"), or %NULL
 */
gchar *
lattice_game_cards_dup_seat_note(
	LatticeGame *self,
	guint        seat
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), NULL);

	s = card_state(self);
	if (s == NULL || seat >= s->n)
		return NULL;
	if (s->in_hand[seat] && s->folded[seat])
		return g_strdup("folded");
	if (s->in_hand[seat] && s->allin[seat])
		return g_strdup("all in");
	return g_strdup(s->note[seat]);
}

/**
 * lattice_game_cards_get_n_table_cards:
 * @self: a blackjack or hold'em #LatticeGame
 *
 * Returns: the dealer's cards (blackjack) or the board (hold'em)
 */
guint
lattice_game_cards_get_n_table_cards(
	LatticeGame *self
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	return s != NULL ? s->n_table : 0;
}

/**
 * lattice_game_cards_get_table_card:
 * @self: a blackjack or hold'em #LatticeGame
 * @index: which table card
 *
 * Returns: the card, or %LATTICE_CARD_NONE while face down or opening
 */
gint
lattice_game_cards_get_table_card(
	LatticeGame *self,
	guint        index
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), LATTICE_CARD_NONE);

	s = card_state(self);
	if (s == NULL || index >= s->n_table)
		return LATTICE_CARD_NONE;
	return lattice_deck_card(self, &s->deck, (guint)s->table[index], NULL, NULL);
}

/**
 * lattice_game_cards_get_pot:
 * @self: a blackjack or hold'em #LatticeGame
 *
 * Returns: every chip bet this hand
 */
guint
lattice_game_cards_get_pot(
	LatticeGame *self
){
	CardState *s;
	guint pot;
	guint seat;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	pot = 0;
	for (seat = 0; s != NULL && seat < s->n; seat++)
		pot += s->kind == LATTICE_GAME_KIND_BLACKJACK ? s->bet[seat] : s->total[seat];
	return pot;
}

/**
 * lattice_game_cards_get_to_call:
 * @self: a hold'em #LatticeGame
 *
 * Returns: what this client's player must add to stay in this round
 */
guint
lattice_game_cards_get_to_call(
	LatticeGame *self
){
	CardState *s;
	gint own;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	own = lattice_game_get_own_seat(self);
	if (s == NULL || own < 0 || s->kind != LATTICE_GAME_KIND_POKER)
		return 0;
	return MIN(s->current_bet - s->bet[own], s->chips[own]);
}

/**
 * lattice_game_cards_get_min_raise:
 * @self: a blackjack or hold'em #LatticeGame
 *
 * Returns: the smallest amount lattice_game_cards_act() takes with
 *   %LATTICE_CARD_ACTION_RAISE: the minimum bet (blackjack) or the
 *   smallest total to raise to (hold'em)
 */
guint
lattice_game_cards_get_min_raise(
	LatticeGame *self
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	if (s == NULL)
		return 0;
	if (s->kind == LATTICE_GAME_KIND_BLACKJACK)
		return BJ_MIN_BET;
	return s->current_bet + s->min_raise;
}

/**
 * lattice_game_cards_get_button:
 * @self: a hold'em #LatticeGame
 *
 * Returns: the dealer button's seat, or -1 outside hold'em
 */
gint
lattice_game_cards_get_button(
	LatticeGame *self
){
	CardState *s;

	g_return_val_if_fail(LATTICE_IS_GAME(self), -1);

	s = card_state(self);
	return (s != NULL && s->kind == LATTICE_GAME_KIND_POKER) ? s->button : -1;
}

/**
 * lattice_game_cards_get_audit:
 * @self: a blackjack or hold'em #LatticeGame
 * @seat: a seat
 *
 * The check of @seat's part in the previous hand's deal, once every key
 * of that hand was shown: their shuffle was a permutation of the deck
 * they received, their lock used the keys they released.
 *
 * Returns: 1 when it checked out, -1 when @seat was caught cheating,
 *   0 while unknown (not shown yet, being checked, or not dealt in)
 */
gint
lattice_game_cards_get_audit(
	LatticeGame *self,
	guint        seat
){
	CardState *s;
	gint i;

	g_return_val_if_fail(LATTICE_IS_GAME(self), 0);

	s = card_state(self);
	if (s == NULL || s->prev.n == 0)
		return 0;
	i = lattice_deck_participant(&s->prev, seat);
	if (i < 0)
		return 0;
	return lattice_deck_audit_verdict(self, &s->prev, (guint)i);
}
