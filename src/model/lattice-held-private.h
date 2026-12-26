/* lattice-held-private.h - how the held messages' rooms are made
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_HELD_PRIVATE_H
#define LATTICE_HELD_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-held-private.h is internal to liblattice."
#endif

#include <json-glib/json-glib.h>
#include "model/lattice-held.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL LatticeHeldRoom *
lattice_held_room_new_internal(
	const gchar *room_id,
	guint        n_messages,
	guint        n_maybe_sent
);

/* The daemon's description of the rooms, and what a client makes of it. */
G_GNUC_INTERNAL JsonArray *
lattice_held_rooms_to_json_internal(
	GListModel *rooms
);

G_GNUC_INTERNAL GPtrArray *
lattice_held_rooms_from_json_internal(
	JsonArray *array
);

/* Makes @store hold @rooms; TRUE if that changed anything. */
G_GNUC_INTERNAL gboolean
lattice_held_rooms_update_internal(
	GListStore *store,
	GPtrArray  *rooms
);

G_END_DECLS

#endif /* LATTICE_HELD_PRIVATE_H */
