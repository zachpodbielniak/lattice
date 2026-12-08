/* lattice-demo-polls-private.h - the offline demo's polls and locations
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DEMO_POLLS_PRIVATE_H
#define LATTICE_DEMO_POLLS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-demo-polls-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

typedef struct _LatticeDemoPolls LatticeDemoPolls;

G_GNUC_INTERNAL LatticeDemoPolls *
lattice_demo_polls_new(
	const gchar *own_user_id
);

G_GNUC_INTERNAL void
lattice_demo_polls_free(
	LatticeDemoPolls *self
);

G_GNUC_INTERNAL void
lattice_demo_polls_fill_showcase(
	LatticeDemoPolls     *self,
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	gint64                now_ms,
	gint64                today,
	gint64                span
);

G_GNUC_INTERNAL GListModel *
lattice_demo_polls_get_live(
	LatticeDemoPolls *self,
	const gchar      *room_id
);

G_GNUC_INTERNAL void
lattice_demo_polls_attach(
	LatticeDemoPolls      *self,
	GObject               *owner,
	LatticeChatController *controller
);

G_END_DECLS

#endif /* LATTICE_DEMO_POLLS_PRIVATE_H */
