/* lattice-bridge-games-private.h - one room's games, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice: the matrix-glib bridge keeps one of these per
 * room (lattice-bridge-games.c).  It turns game start events into
 * LatticeGames on their timeline rows, routes action events to their
 * game, sends what the games and the chat controller ask to send, and
 * fetches a game's history (/relations) once its start is seen.
 */

#ifndef LATTICE_BRIDGE_GAMES_PRIVATE_H
#define LATTICE_BRIDGE_GAMES_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-bridge-games-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

typedef struct _LatticeBridgeGames LatticeBridgeGames;

G_GNUC_INTERNAL LatticeBridgeGames *
lattice_bridge_games_new(
	LatticeAccount *account,
	MatrixRoom     *room,
	const gchar    *own_user_id
);

G_GNUC_INTERNAL void
lattice_bridge_games_free(
	LatticeBridgeGames *self
);

G_GNUC_INTERNAL void
lattice_bridge_games_attach_main(
	LatticeBridgeGames   *self,
	LatticeTimelineModel *timeline
);

G_GNUC_INTERNAL void
lattice_bridge_games_feed(
	LatticeBridgeGames *self,
	MatrixEvent        *event
);

G_GNUC_INTERNAL void
lattice_bridge_games_start(
	LatticeBridgeGames  *self,
	LatticeGameKind      kind,
	const gchar * const *players
);

G_END_DECLS

#endif /* LATTICE_BRIDGE_GAMES_PRIVATE_H */
