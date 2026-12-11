/* lattice-demo-games-private.h - the offline demo's games
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice: part of LatticeDemoSource (`lattice --demo`).
 */

#ifndef LATTICE_DEMO_GAMES_PRIVATE_H
#define LATTICE_DEMO_GAMES_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-demo-games-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

typedef struct _LatticeDemoGames LatticeDemoGames;

G_GNUC_INTERNAL LatticeDemoGames *
lattice_demo_games_new(
	const gchar *own_user_id
);

G_GNUC_INTERNAL void
lattice_demo_games_free(
	LatticeDemoGames *self
);

/* the showcase: a game of each kind under way in @room_id */
G_GNUC_INTERNAL void
lattice_demo_games_fill_showcase(
	LatticeDemoGames     *self,
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	gint64                now_ms
);

/* plays the server for a room's /game */
G_GNUC_INTERNAL void
lattice_demo_games_attach(
	LatticeDemoGames      *self,
	GObject               *owner,
	LatticeChatController *controller
);

G_END_DECLS

#endif /* LATTICE_DEMO_GAMES_PRIVATE_H */
