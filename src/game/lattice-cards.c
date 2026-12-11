/* lattice-cards.c - playing cards and poker hand ranking
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A card is a number 0..51: rank = card % 13 (0 is a two, 12 an ace),
 * suit = card / 13 (clubs, diamonds, hearts, spades).  The deck
 * protocol (lattice-game-deck.c) deals these numbers; everything here
 * is plain arithmetic on them.
 */

#include "lattice.h"

#include <string.h>

G_DEFINE_ENUM_TYPE(LatticePokerHand, lattice_poker_hand,
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_HIGH_CARD, "high-card"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_PAIR, "pair"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_TWO_PAIR, "two-pair"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_THREE_OF_A_KIND, "three-of-a-kind"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_STRAIGHT, "straight"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_FLUSH, "flush"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_FULL_HOUSE, "full-house"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_FOUR_OF_A_KIND, "four-of-a-kind"),
	G_DEFINE_ENUM_VALUE(LATTICE_POKER_HAND_STRAIGHT_FLUSH, "straight-flush"))

/**
 * lattice_card_rank:
 * @card: a card, 0 to 51
 *
 * Returns: the rank, 0 (two) to 12 (ace), or -1 for anything else
 */
gint
lattice_card_rank(
	gint card
){
	if (card < 0 || card >= LATTICE_CARD_DECK_SIZE)
		return -1;
	return card % 13;
}

/**
 * lattice_card_suit:
 * @card: a card, 0 to 51
 *
 * Returns: the suit, 0 (clubs), 1 (diamonds), 2 (hearts) or 3 (spades),
 *   or -1 for anything else
 */
gint
lattice_card_suit(
	gint card
){
	if (card < 0 || card >= LATTICE_CARD_DECK_SIZE)
		return -1;
	return card / 13;
}

/**
 * lattice_card_is_red:
 * @card: a card, 0 to 51
 *
 * Returns: whether @card is a diamond or a heart
 */
gboolean
lattice_card_is_red(
	gint card
){
	gint suit;

	suit = lattice_card_suit(card);
	return suit == 1 || suit == 2;
}

/**
 * lattice_card_name:
 * @card: a card, 0 to 51, or %LATTICE_CARD_NONE
 *
 * Returns: (transfer full): the card as rank and suit symbol ("A♠",
 *   "10♥"), or "??" for a card nobody can see
 */
gchar *
lattice_card_name(
	gint card
){
	static const gchar * const ranks[13] = {
		"2", "3", "4", "5", "6", "7", "8", "9", "10", "J", "Q", "K", "A"
	};
	static const gchar * const suits[4] = { "♣", "♦", "♥", "♠" };

	if (card < 0 || card >= LATTICE_CARD_DECK_SIZE)
		return g_strdup("??");
	return g_strconcat(ranks[card % 13], suits[card / 13], NULL);
}

/**
 * lattice_blackjack_hand_value:
 * @cards: (array length=n_cards): the cards of a hand
 * @n_cards: how many
 * @out_soft: (out) (optional): whether an ace still counts as eleven
 *
 * The blackjack total: number cards at face value, pictures ten, an ace
 * eleven unless that busts the hand.  Cards nobody can see count zero.
 *
 * Returns: the best total
 */
guint
lattice_blackjack_hand_value(
	const gint *cards,
	guint       n_cards,
	gboolean   *out_soft
){
	guint total;
	guint aces;
	guint i;

	total = 0;
	aces = 0;
	for (i = 0; i < n_cards; i++)
	{
		gint rank;

		rank = lattice_card_rank(cards[i]);
		if (rank < 0)
			continue;
		if (rank == 12)
		{
			aces++;
			total += 11;
		}
		else if (rank >= 8)
			total += 10;
		else
			total += (guint)rank + 2;
	}
	/* demote aces from eleven to one while the hand is bust */
	while (total > 21 && aces > 0)
	{
		total -= 10;
		aces--;
	}
	if (out_soft != NULL)
		*out_soft = aces > 0;
	return total;
}

/* ── Poker ───────────────────────────────────────────────────────────── */

/*
 * score_five:
 *
 * A comparable score for exactly five cards: the category in bits
 * 20..23 and up to five tie-break ranks, four bits each, most
 * significant first.
 */
static guint32
score_five(
	const gint cards[5]
){
	guint counts[13];
	guint suit_count[4];
	guint32 score;
	gint order[5];
	guint n_order;
	gint r;
	gint straight_high;
	gboolean flush;
	guint i;
	guint run;
	LatticePokerHand category;

	memset(counts, 0, sizeof(counts));
	memset(suit_count, 0, sizeof(suit_count));
	for (i = 0; i < 5; i++)
	{
		counts[cards[i] % 13]++;
		suit_count[cards[i] / 13]++;
	}
	flush = FALSE;
	for (i = 0; i < 4; i++)
		if (suit_count[i] == 5)
			flush = TRUE;

	/* straight: five distinct ranks in a row; the wheel A-2-3-4-5 is
	 * five-high */
	straight_high = -1;
	run = 0;
	for (r = 12; r >= 0; r--)
	{
		run = counts[r] == 1 ? run + 1 : 0;
		if (run == 5)
		{
			straight_high = r + 4;
			break;
		}
	}
	if (straight_high < 0 && counts[12] == 1 && counts[0] == 1 && counts[1] == 1
	    && counts[2] == 1 && counts[3] == 1)
		straight_high = 3;

	/* tie-break order: by multiplicity, then by rank, high first */
	n_order = 0;
	for (i = 4; i >= 1; i--)
		for (r = 12; r >= 0; r--)
			if (counts[r] == i)
				order[n_order++] = r;

	if (straight_high >= 0 && flush)
		category = LATTICE_POKER_HAND_STRAIGHT_FLUSH;
	else if (counts[order[0]] == 4)
		category = LATTICE_POKER_HAND_FOUR_OF_A_KIND;
	else if (counts[order[0]] == 3 && counts[order[1]] == 2)
		category = LATTICE_POKER_HAND_FULL_HOUSE;
	else if (flush)
		category = LATTICE_POKER_HAND_FLUSH;
	else if (straight_high >= 0)
		category = LATTICE_POKER_HAND_STRAIGHT;
	else if (counts[order[0]] == 3)
		category = LATTICE_POKER_HAND_THREE_OF_A_KIND;
	else if (counts[order[0]] == 2 && counts[order[1]] == 2)
		category = LATTICE_POKER_HAND_TWO_PAIR;
	else if (counts[order[0]] == 2)
		category = LATTICE_POKER_HAND_PAIR;
	else
		category = LATTICE_POKER_HAND_HIGH_CARD;

	score = (guint32)category << 20;
	if (category == LATTICE_POKER_HAND_STRAIGHT || category == LATTICE_POKER_HAND_STRAIGHT_FLUSH)
		return score | ((guint32)straight_high << 16);
	for (i = 0; i < n_order; i++)
		score |= (guint32)order[i] << (16 - 4 * i);
	return score;
}

/**
 * lattice_poker_evaluate:
 * @cards: (array length=n_cards): five to seven cards
 * @n_cards: how many (5, 6 or 7)
 *
 * Scores the best five-card hand that can be made from @cards.  Higher
 * scores win, equal scores split.  Invalid input (a card out of range,
 * a duplicate, the wrong count) scores 0.
 *
 * Returns: the score; lattice_poker_score_hand() gives its category
 */
guint32
lattice_poker_evaluate(
	const gint *cards,
	guint       n_cards
){
	guint32 best;
	guint64 seen;
	guint a;
	guint b;
	guint i;

	if (cards == NULL || n_cards < 5 || n_cards > 7)
		return 0;
	seen = 0;
	for (i = 0; i < n_cards; i++)
	{
		if (cards[i] < 0 || cards[i] >= LATTICE_CARD_DECK_SIZE || (seen & (G_GUINT64_CONSTANT(1) << cards[i])))
			return 0;
		seen |= G_GUINT64_CONSTANT(1) << cards[i];
	}

	/* every five-card subset: leave out two (or one, or none) cards */
	best = 0;
	for (a = 0; a < n_cards; a++)
		for (b = a; b < n_cards; b++)
		{
			gint five[5];
			guint n;
			guint32 s;

			if (n_cards == 7 && a == b)
				continue;
			if (n_cards == 6 && a != b)
				continue;
			if (n_cards == 5 && !(a == 0 && b == 0))
				continue;
			n = 0;
			for (i = 0; i < n_cards; i++)
			{
				if (n_cards == 5 || (i != a && i != b))
					five[n++] = cards[i];
			}
			if (n != 5)
				continue;
			s = score_five(five);
			if (s > best)
				best = s;
		}
	return best;
}

/**
 * lattice_poker_score_hand:
 * @score: a score from lattice_poker_evaluate()
 *
 * Returns: the category of the scored hand
 */
LatticePokerHand
lattice_poker_score_hand(
	guint32 score
){
	guint32 category;

	category = score >> 20;
	if (category > LATTICE_POKER_HAND_STRAIGHT_FLUSH)
		return LATTICE_POKER_HAND_HIGH_CARD;
	return (LatticePokerHand)category;
}

/**
 * lattice_poker_hand_name:
 * @hand: a category
 *
 * Returns: the category in words ("full house")
 */
const gchar *
lattice_poker_hand_name(
	LatticePokerHand hand
){
	switch (hand)
	{
	case LATTICE_POKER_HAND_PAIR:            return "a pair";
	case LATTICE_POKER_HAND_TWO_PAIR:        return "two pair";
	case LATTICE_POKER_HAND_THREE_OF_A_KIND: return "three of a kind";
	case LATTICE_POKER_HAND_STRAIGHT:        return "a straight";
	case LATTICE_POKER_HAND_FLUSH:           return "a flush";
	case LATTICE_POKER_HAND_FULL_HOUSE:      return "a full house";
	case LATTICE_POKER_HAND_FOUR_OF_A_KIND:  return "four of a kind";
	case LATTICE_POKER_HAND_STRAIGHT_FLUSH:  return "a straight flush";
	case LATTICE_POKER_HAND_HIGH_CARD:
	default:                                 return "high card";
	}
}
