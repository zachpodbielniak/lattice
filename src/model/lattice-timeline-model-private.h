/* lattice-timeline-model-private.h - adding many events at once, and what
 * is read as it comes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The rows (day dividers, runs) are worked out from every loaded event,
 * so a page of older history added one event at a time costs the page
 * times the whole chat.  Between a freeze and its thaw events are only
 * taken in; the thaw works the rows out once and reports one change.
 */

#ifndef LATTICE_TIMELINE_MODEL_PRIVATE_H
#define LATTICE_TIMELINE_MODEL_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-timeline-model-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL void
lattice_timeline_model_freeze_internal(
	LatticeTimelineModel *self
);

G_GNUC_INTERNAL void
lattice_timeline_model_thaw_internal(
	LatticeTimelineModel *self
);

/* The room is marked read: what arrives in view gets no unread marker. */
G_GNUC_INTERNAL void
lattice_timeline_model_seen_internal(
	LatticeTimelineModel *self
);

/* lattice_chat_run_is_start() for a caller that knows whether the day changed. */
G_GNUC_INTERNAL gboolean
lattice_chat_run_is_start_internal(
	const gchar *previous_sender,
	gint64       previous_ms,
	const gchar *sender,
	gint64       timestamp_ms,
	gint64       gap_ms,
	gboolean     day_changed
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_MODEL_PRIVATE_H */
