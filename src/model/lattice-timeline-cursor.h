/* lattice-timeline-cursor.h - moving through messages by key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TIMELINE_CURSOR_H
#define LATTICE_TIMELINE_CURSOR_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

#include "model/lattice-timeline-item.h"

G_BEGIN_DECLS

const gchar *
lattice_timeline_cursor_key(
	LatticeTimelineItem *item
);

gboolean
lattice_timeline_cursor_accepts(
	LatticeTimelineItem *item
);

gint
lattice_timeline_cursor_find(
	GListModel  *timeline,
	const gchar *key
);

gint
lattice_timeline_cursor_step(
	GListModel *timeline,
	gint        position,
	gint        reading,
	gint        count
);

gint
lattice_timeline_cursor_end(
	GListModel *timeline,
	gboolean    newest
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_CURSOR_H */
