/* lattice-game-deck-private.h - the mental-poker deck of one hand
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice (lattice-game-deck.c, used by the card games in
 * lattice-game-cards.c).  docs/games/index.org describes the protocol.
 */

#ifndef LATTICE_GAME_DECK_PRIVATE_H
#define LATTICE_GAME_DECK_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-game-deck-private.h is internal to liblattice."
#endif

#include "game/lattice-game-private.h"

G_BEGIN_DECLS

/* longest base64 element or key on the wire (256 bytes -> 342 chars) */
#define LATTICE_DECK_MAX_ELEMENT (400)

typedef enum
{
	LATTICE_DECK_POS_UNUSED,   /* still in the deck */
	LATTICE_DECK_POS_HIDDEN,   /* dealt face down: nobody reads it yet */
	LATTICE_DECK_POS_PRIVATE,  /* dealt to one seat: everyone else's keys */
	LATTICE_DECK_POS_PUBLIC    /* face up: everyone's keys */
} LatticeDeckPos;

typedef struct
{
	guint          hand;
	guint          n;                                   /* participants */
	guint          seats[LATTICE_GAME_MAX_PLAYERS];     /* participant -> seat */
	guint          stage;                               /* 0..n shuffles, n..2n locks */
	gchar        **decks[2 * LATTICE_GAME_MAX_PLAYERS]; /* published decks */
	LatticeDeckPos vis[LATTICE_CARD_DECK_SIZE];
	gint           owner[LATTICE_CARD_DECK_SIZE];       /* seat of a PRIVATE card */
	gchar         *keys[LATTICE_CARD_DECK_SIZE][LATTICE_GAME_MAX_PLAYERS];
	guint          next;                                /* next position to deal */
	gboolean       audited[LATTICE_GAME_MAX_PLAYERS];
	gchar         *audit_deck_key[LATTICE_GAME_MAX_PLAYERS];
	gchar        **audit_keys[LATTICE_GAME_MAX_PLAYERS];  /* 52 each */
	gboolean       void_;                               /* abandoned */
	gchar         *session[LATTICE_GAME_MAX_PLAYERS];   /* who shuffled: it alone has the participant's keys */
} LatticeDeck;

G_GNUC_INTERNAL void
lattice_deck_init(
	LatticeDeck *deck,
	guint        hand,
	const guint *seats,
	guint        n
);

G_GNUC_INTERNAL void
lattice_deck_clear(
	LatticeDeck *deck
);

/* whether this client's player is in the deal with keys another of their
 * sessions has */
G_GNUC_INTERNAL gboolean
lattice_deck_is_elsewhere(
	LatticeGame       *game,
	const LatticeDeck *deck
);

G_GNUC_INTERNAL gboolean
lattice_deck_ready(
	const LatticeDeck *deck
);

G_GNUC_INTERNAL gint
lattice_deck_participant(
	const LatticeDeck *deck,
	guint              seat
);

/* deals the next position with @vis (and @owner for PRIVATE); -1 when
 * the deck is empty */
G_GNUC_INTERNAL gint
lattice_deck_deal(
	LatticeDeck    *deck,
	LatticeDeckPos  vis,
	gint            owner
);

/* turns a dealt position face up (a hole card at showdown, the
 * dealer's hole card) */
G_GNUC_INTERNAL void
lattice_deck_open(
	LatticeDeck *deck,
	guint        pos
);

/* whether every key @pos needs has been released */
G_GNUC_INTERNAL gboolean
lattice_deck_keys_complete(
	const LatticeDeck *deck,
	guint              pos
);

/* whether every dealt position has all its keys */
G_GNUC_INTERNAL gboolean
lattice_deck_all_keys_in(
	const LatticeDeck *deck
);

/* the seat whose key is still missing for a dealt position, or -1 */
G_GNUC_INTERNAL gint
lattice_deck_waiting_on(
	const LatticeDeck *deck
);

/* shuffle, lock, keys, audit actions; REJECT for anything else */
G_GNUC_INTERNAL LatticeGameApply
lattice_deck_apply(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        seat,
	const gchar *action,
	JsonObject  *content
);

/*
 * lattice_deck_card:
 *
 * A face-up card: its value when computed, else LATTICE_CARD_NONE and
 * @out_pending set while it is being computed (started here once all
 * keys are in).  @out_broken is set when the keys do not open a card.
 */
G_GNUC_INTERNAL gint
lattice_deck_card(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        pos,
	gboolean    *out_pending,
	gboolean    *out_broken
);

/* this client's own private card (computed locally), or NONE */
G_GNUC_INTERNAL gint
lattice_deck_own_card(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        pos
);

/* what this client owes the deck: its shuffle or lock, keys, an audit
 * once @hand_over */
G_GNUC_INTERNAL void
lattice_deck_duties(
	LatticeGame *game,
	LatticeDeck *deck,
	gboolean     hand_over
);

/* whether this client lost the keys of this deal (restarted) */
G_GNUC_INTERNAL gboolean
lattice_deck_keys_lost(
	LatticeGame *game,
	LatticeDeck *deck
);

/* the audit of @participant: 1 checked, -1 caught cheating, 0 unknown */
G_GNUC_INTERNAL gint
lattice_deck_audit_verdict(
	LatticeGame *game,
	LatticeDeck *deck,
	guint        participant
);

/* the keys of this client's hands, as JSON and back (LatticeGameEngine) */
G_GNUC_INTERNAL JsonObject *
lattice_deck_secrets_dup(
	gpointer secrets
);

G_GNUC_INTERNAL gpointer
lattice_deck_secrets_read(
	JsonObject *object
);

G_GNUC_INTERNAL void
lattice_deck_secrets_free(
	gpointer secrets
);

G_END_DECLS

#endif /* LATTICE_GAME_DECK_PRIVATE_H */
