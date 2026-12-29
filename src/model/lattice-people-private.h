/* lattice-people-private.h - gathering the people the user knows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PEOPLE_PRIVATE_H
#define LATTICE_PEOPLE_PRIVATE_H

#include <gio/gio.h>

G_BEGIN_DECLS

typedef struct _LatticePeopleGatherer LatticePeopleGatherer;

LatticePeopleGatherer *
lattice_people_gatherer_new(
	const gchar         *own_user_id,
	const gchar * const *ignored
);

void
lattice_people_gatherer_free(
	LatticePeopleGatherer *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticePeopleGatherer, lattice_people_gatherer_free)

void
lattice_people_gatherer_add(
	LatticePeopleGatherer *self,
	const gchar           *user_id,
	const gchar           *display_name,
	const gchar           *avatar_mxc,
	guint                  room_size
);

void
lattice_people_gatherer_add_direct(
	LatticePeopleGatherer *self,
	const gchar           *user_id,
	gint64                 activity_ms
);

GListModel *
lattice_people_gatherer_finish(
	LatticePeopleGatherer *self
);

gint
lattice_people_rank_internal(
	const gchar *folded_query,
	const gchar *primary,
	const gchar *secondary
);

G_END_DECLS

#endif /* LATTICE_PEOPLE_PRIVATE_H */
