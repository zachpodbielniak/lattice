/* lattice-room-list-item-private.h - what the room list model changes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROOM_LIST_ITEM_PRIVATE_H
#define LATTICE_ROOM_LIST_ITEM_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-room-list-item-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

LatticeRoomListItem *
lattice_room_list_item_new_from_data(
	const LatticeRoomData *data
);

/* Returns TRUE if anything visible changed. */
gboolean
lattice_room_list_item_update(
	LatticeRoomListItem   *self,
	const LatticeRoomData *data
);

/* Case-folded name, alias and id, for filtering. */
const gchar *
lattice_room_list_item_get_search_key(
	LatticeRoomListItem *self
);

const gchar *
lattice_room_list_item_get_sort_name(
	LatticeRoomListItem *self
);

/* AI triage's mark (NULL or "" clears); TRUE if it changed */
gboolean
lattice_room_list_item_set_ai_mark_internal(
	LatticeRoomListItem *self,
	const gchar         *mark
);

/* the direct chat partner's presence and status; TRUE if it changed */
gboolean
lattice_room_list_item_set_presence_internal(
	LatticeRoomListItem *self,
	LatticePresence      presence,
	const gchar         *status
);

G_END_DECLS

#endif /* LATTICE_ROOM_LIST_ITEM_PRIVATE_H */
