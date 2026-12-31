/* lattice-timeline-item-private.h - mutators the timeline model uses
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Items are read-only to everyone but LatticeTimelineModel, which
 * changes them and then reports the change with items-changed.  Every
 * mutator returns whether anything changed, so the model knows which
 * rows to report.
 */

#ifndef LATTICE_TIMELINE_ITEM_PRIVATE_H
#define LATTICE_TIMELINE_ITEM_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-timeline-item-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

LatticeTimelineItem *
lattice_timeline_item_new_from_event(
	const LatticeEventData *data,
	const gchar            *own_user_id,
	const gchar            *monospace_family
);

LatticeTimelineItem *
lattice_timeline_item_new_virtual(
	LatticeTimelineItemKind  kind,
	gint64                   timestamp_ms,
	const gchar             *label
);

void
lattice_timeline_item_load(
	LatticeTimelineItem    *self,
	const LatticeEventData *data,
	const gchar            *own_user_id,
	const gchar            *monospace_family
);

gboolean
lattice_timeline_item_set_run_start(
	LatticeTimelineItem *self,
	gboolean             run_start
);

gboolean
lattice_timeline_item_set_label(
	LatticeTimelineItem *self,
	const gchar         *label
);

gboolean
lattice_timeline_item_apply_edit(
	LatticeTimelineItem    *self,
	const LatticeEventData *edit,
	const gchar            *monospace_family
);

gboolean
lattice_timeline_item_redact(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_add_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	const gchar         *sender,
	const gchar         *shortcode,
	gboolean             mine
);

gboolean
lattice_timeline_item_remove_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	const gchar         *sender,
	gboolean             mine
);

gboolean
lattice_timeline_item_set_read_by(
	LatticeTimelineItem *self,
	GPtrArray           *users
);

gboolean
lattice_timeline_item_set_send_state(
	LatticeTimelineItem *self,
	LatticeSendState     state
);

gboolean
lattice_timeline_item_set_send_error(
	LatticeTimelineItem *self,
	const gchar         *reason
);

gboolean
lattice_timeline_item_set_held(
	LatticeTimelineItem *self,
	LatticeHeldState     held
);

gboolean
lattice_timeline_item_set_reply_preview(
	LatticeTimelineItem *self,
	const gchar         *preview
);

gboolean
lattice_timeline_item_set_thread(
	LatticeTimelineItem *self,
	LatticeThread       *thread
);

gboolean
lattice_timeline_item_set_url_preview(
	LatticeTimelineItem *self,
	LatticeUrlPreview   *preview
);

gboolean
lattice_timeline_item_set_poll(
	LatticeTimelineItem *self,
	LatticePoll         *poll
);

void
lattice_timeline_item_poll_changed(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_set_game(
	LatticeTimelineItem *self,
	LatticeGame         *game
);

void
lattice_timeline_item_game_changed(
	LatticeTimelineItem *self
);

gchar *
lattice_timeline_item_dup_preview(
	LatticeTimelineItem *self
);

G_GNUC_INTERNAL void
lattice_timeline_item_rerender(
	LatticeTimelineItem *self,
	const gchar         *mono
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_ITEM_PRIVATE_H */
