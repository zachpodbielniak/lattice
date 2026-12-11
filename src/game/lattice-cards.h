/* lattice-cards.h - playing cards and poker hand ranking
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CARDS_H
#define LATTICE_CARDS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_CARD_DECK_SIZE:
 *
 * Cards in a deck.  Card i has rank i % 13 (0 = two .. 12 = ace) and
 * suit i / 13 (clubs, diamonds, hearts, spades).
 */
#define LATTICE_CARD_DECK_SIZE (52)

/**
 * LATTICE_CARD_NONE:
 *
 * A card nobody can see yet (face down, or not dealt).
 */
#define LATTICE_CARD_NONE (-1)

/**
 * LatticePokerHand:
 * @LATTICE_POKER_HAND_HIGH_CARD: no pair
 * @LATTICE_POKER_HAND_PAIR: one pair
 * @LATTICE_POKER_HAND_TWO_PAIR: two pairs
 * @LATTICE_POKER_HAND_THREE_OF_A_KIND: three of a kind
 * @LATTICE_POKER_HAND_STRAIGHT: five in sequence (A-2-3-4-5 counts)
 * @LATTICE_POKER_HAND_FLUSH: five of one suit
 * @LATTICE_POKER_HAND_FULL_HOUSE: three of a kind and a pair
 * @LATTICE_POKER_HAND_FOUR_OF_A_KIND: four of a kind
 * @LATTICE_POKER_HAND_STRAIGHT_FLUSH: a straight in one suit
 *
 * The category of a poker hand, weakest first.  Append-only.
 */
typedef enum
{
	LATTICE_POKER_HAND_HIGH_CARD,
	LATTICE_POKER_HAND_PAIR,
	LATTICE_POKER_HAND_TWO_PAIR,
	LATTICE_POKER_HAND_THREE_OF_A_KIND,
	LATTICE_POKER_HAND_STRAIGHT,
	LATTICE_POKER_HAND_FLUSH,
	LATTICE_POKER_HAND_FULL_HOUSE,
	LATTICE_POKER_HAND_FOUR_OF_A_KIND,
	LATTICE_POKER_HAND_STRAIGHT_FLUSH
} LatticePokerHand;

GType
lattice_poker_hand_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_POKER_HAND (lattice_poker_hand_get_type ())

gint
lattice_card_rank(
	gint card
);

gint
lattice_card_suit(
	gint card
);

gchar *
lattice_card_name(
	gint card
);

gboolean
lattice_card_is_red(
	gint card
);

guint
lattice_blackjack_hand_value(
	const gint *cards,
	guint       n_cards,
	gboolean   *out_soft
);

guint32
lattice_poker_evaluate(
	const gint *cards,
	guint       n_cards
);

LatticePokerHand
lattice_poker_score_hand(
	guint32 score
);

const gchar *
lattice_poker_hand_name(
	LatticePokerHand hand
);

G_END_DECLS

#endif /* LATTICE_CARDS_H */
