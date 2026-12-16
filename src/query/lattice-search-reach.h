/* lattice-search-reach.h - how far back a chat can be searched
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SEARCH_REACH_H
#define LATTICE_SEARCH_REACH_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-app.h"

G_BEGIN_DECLS

/**
 * LATTICE_SEARCH_REACH_MAX_MESSAGES:
 *
 * How many messages one lattice_search_reach_fetch() loads before it
 * pauses and lets the user decide whether to go on.
 */
#define LATTICE_SEARCH_REACH_MAX_MESSAGES (10000)

/**
 * LatticeSearchReachState:
 * @LATTICE_SEARCH_REACH_UNKNOWN: not worked out yet
 * @LATTICE_SEARCH_REACH_PARTIAL: the homeserver has older messages, which
 *   a search does not cover
 * @LATTICE_SEARCH_REACH_START: the whole chat, from its start
 * @LATTICE_SEARCH_REACH_END: everything the homeserver gives this account
 *   (it has nothing older, but the chat's start is not in it)
 * @LATTICE_SEARCH_REACH_OFF: the chat is not searched: search.enabled is
 *   off, or it is encrypted and search.index_encrypted is
 *
 * How much of a chat a search covers.
 */
typedef enum
{
	LATTICE_SEARCH_REACH_UNKNOWN,
	LATTICE_SEARCH_REACH_PARTIAL,
	LATTICE_SEARCH_REACH_START,
	LATTICE_SEARCH_REACH_END,
	LATTICE_SEARCH_REACH_OFF
} LatticeSearchReachState;

GType
lattice_search_reach_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_SEARCH_REACH_STATE (lattice_search_reach_state_get_type())

#define LATTICE_TYPE_SEARCH_REACH (lattice_search_reach_get_type())
G_DECLARE_FINAL_TYPE(LatticeSearchReach, lattice_search_reach, LATTICE, SEARCH_REACH, GObject)

LatticeSearchReach *
lattice_search_reach_new(
	LatticeApp  *app,
	const gchar *room_id
);

const gchar *
lattice_search_reach_get_room_id(
	LatticeSearchReach *self
);

LatticeSearchReachState
lattice_search_reach_get_state(
	LatticeSearchReach *self
);

gint64
lattice_search_reach_get_oldest(
	LatticeSearchReach *self
);

guint
lattice_search_reach_get_unreadable(
	LatticeSearchReach *self
);

gboolean
lattice_search_reach_get_fetching(
	LatticeSearchReach *self
);

guint
lattice_search_reach_get_fetched(
	LatticeSearchReach *self
);

const gchar *
lattice_search_reach_get_error(
	LatticeSearchReach *self
);

gboolean
lattice_search_reach_can_fetch(
	LatticeSearchReach *self
);

void
lattice_search_reach_fetch(
	LatticeSearchReach *self
);

void
lattice_search_reach_stop(
	LatticeSearchReach *self
);

gchar *
lattice_search_reach_dup_status(
	LatticeSearchReach *self
);

gchar *
lattice_search_reach_dup_action(
	LatticeSearchReach  *self,
	gchar              **detail
);

G_END_DECLS

#endif /* LATTICE_SEARCH_REACH_H */
