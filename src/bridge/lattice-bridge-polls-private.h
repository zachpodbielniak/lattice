/* lattice-bridge-polls-private.h - one room's polls and live locations, from matrix-glib
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Internal to liblattice: the matrix-glib bridge keeps one of these per
 * room (lattice-bridge-polls.c).  It turns MatrixPollTally into the
 * LatticePolls the timeline rows carry, the room's beacon_info state and
 * beacon events into LatticeLiveLocations, and the chat controller's
 * ::poll and ::location actions into matrix-glib sends.
 */

#ifndef LATTICE_BRIDGE_POLLS_PRIVATE_H
#define LATTICE_BRIDGE_POLLS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-bridge-polls-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* The fallback text of an m.poll.end. */
#define LATTICE_BRIDGE_POLL_END_TEXT "The poll has ended."

typedef struct _LatticeBridgePolls LatticeBridgePolls;

G_GNUC_INTERNAL LatticeBridgePolls *
lattice_bridge_polls_new(
	LatticeAccount *account,
	MatrixRoom     *room,
	const gchar    *own_user_id
);

G_GNUC_INTERNAL void
lattice_bridge_polls_free(
	LatticeBridgePolls *self
);

G_GNUC_INTERNAL void
lattice_bridge_polls_attach_main(
	LatticeBridgePolls   *self,
	LatticeTimelineModel *timeline
);

G_GNUC_INTERNAL void
lattice_bridge_polls_feed(
	LatticeBridgePolls *self,
	MatrixEvent        *event
);

G_GNUC_INTERNAL void
lattice_bridge_polls_state_changed(
	LatticeBridgePolls *self,
	const gchar        *event_type
);

G_GNUC_INTERNAL GListModel *
lattice_bridge_polls_get_live(
	LatticeBridgePolls *self
);

G_GNUC_INTERNAL void
lattice_bridge_polls_run_poll(
	LatticeBridgePolls  *self,
	LatticePollAction    action,
	LatticePoll         *poll,
	const gchar * const *answer_ids
);

G_GNUC_INTERNAL void
lattice_bridge_polls_run_location(
	LatticeBridgePolls    *self,
	LatticeLocationAction  action,
	LatticeLocation       *location,
	const gchar           *description,
	gint64                 duration_ms
);

G_END_DECLS

#endif /* LATTICE_BRIDGE_POLLS_PRIVATE_H */
