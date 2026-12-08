/* lattice-demo-threads-private.h - the offline demo account's threads
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DEMO_THREADS_PRIVATE_H
#define LATTICE_DEMO_THREADS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-demo-threads-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

typedef struct _LatticeDemoThreads LatticeDemoThreads;

G_GNUC_INTERNAL LatticeDemoThreads *
lattice_demo_threads_new(
	const gchar *own_user_id
);

G_GNUC_INTERNAL void
lattice_demo_threads_free(
	LatticeDemoThreads *self
);

G_GNUC_INTERNAL GListModel *
lattice_demo_threads_get_list(
	LatticeDemoThreads *self,
	const gchar        *room_id
);

G_GNUC_INTERNAL LatticeThread *
lattice_demo_threads_lookup(
	LatticeDemoThreads *self,
	const gchar        *room_id,
	const gchar        *root_id
);

G_GNUC_INTERNAL LatticeTimelineModel *
lattice_demo_threads_get_view(
	LatticeDemoThreads   *self,
	const gchar          *room_id,
	const gchar          *root_id,
	LatticeTimelineModel *main_timeline
);

G_GNUC_INTERNAL void
lattice_demo_threads_add_reply(
	LatticeDemoThreads     *self,
	const gchar            *room_id,
	LatticeTimelineModel   *main_timeline,
	const LatticeEventData *reply,
	gboolean                unread
);

G_GNUC_INTERNAL void
lattice_demo_threads_mark_read(
	LatticeDemoThreads *self,
	const gchar        *room_id,
	const gchar        *root_id
);

G_END_DECLS

#endif /* LATTICE_DEMO_THREADS_PRIVATE_H */
