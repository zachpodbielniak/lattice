/* lattice-timeline-model.h - a room timeline as a GListModel
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TIMELINE_MODEL_H
#define LATTICE_TIMELINE_MODEL_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-event-data.h"
#include "model/lattice-timeline-item.h"

G_BEGIN_DECLS

/**
 * LATTICE_TIMELINE_MAX_PENDING:
 *
 * Relations (edits, reactions, redactions) kept while their target is not
 * loaded yet; further ones are dropped until targets arrive.
 */
#define LATTICE_TIMELINE_MAX_PENDING (1024)

#define LATTICE_TYPE_TIMELINE_MODEL (lattice_timeline_model_get_type ())

G_DECLARE_FINAL_TYPE(LatticeTimelineModel, lattice_timeline_model, LATTICE, TIMELINE_MODEL, GObject)

LatticeTimelineModel *
lattice_timeline_model_new(
	const gchar *own_user_id
);

const gchar *
lattice_timeline_model_get_own_user_id(
	LatticeTimelineModel *self
);

void
lattice_timeline_model_set_monospace_family(
	LatticeTimelineModel *self,
	const gchar          *family
);

void
lattice_timeline_model_set_run_gap(
	LatticeTimelineModel *self,
	gint64                gap_ms
);

void
lattice_timeline_model_append_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
);

void
lattice_timeline_model_prepend_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
);

gboolean
lattice_timeline_model_add_local_echo(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
);

gboolean
lattice_timeline_model_set_send_state(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	LatticeSendState      state
);

gboolean
lattice_timeline_model_set_send_failed(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	const gchar          *reason
);

gboolean
lattice_timeline_model_set_held(
	LatticeTimelineModel *self,
	const gchar          *txn_id,
	LatticeHeldState      held
);

gboolean
lattice_timeline_model_remove_local_echo(
	LatticeTimelineModel *self,
	const gchar          *txn_id
);

gboolean
lattice_timeline_model_replace_event(
	LatticeTimelineModel   *self,
	const LatticeEventData *data
);

gboolean
lattice_timeline_model_remove_event(
	LatticeTimelineModel *self,
	const gchar          *event_id
);

void
lattice_timeline_model_set_fully_read(
	LatticeTimelineModel *self,
	const gchar          *event_id
);

const gchar *
lattice_timeline_model_get_fully_read(
	LatticeTimelineModel *self
);

void
lattice_timeline_model_set_receipt(
	LatticeTimelineModel *self,
	const gchar          *user_id,
	const gchar          *event_id
);

LatticeTimelineItem *
lattice_timeline_model_lookup(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	guint                *position
);

guint
lattice_timeline_model_get_n_events(
	LatticeTimelineModel *self
);

LatticeTimelineItem *
lattice_timeline_model_lookup_txn(
	LatticeTimelineModel *self,
	const gchar          *txn_id
);

const gchar *
lattice_timeline_model_find_reaction(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	const gchar          *key,
	const gchar          *sender
);

void
lattice_timeline_model_clear(
	LatticeTimelineModel *self
);

void
lattice_timeline_model_set_thread(
	LatticeTimelineModel *self,
	LatticeThread        *thread
);

void
lattice_timeline_model_set_poll(
	LatticeTimelineModel *self,
	LatticePoll          *poll
);

gboolean
lattice_timeline_model_set_url_preview(
	LatticeTimelineModel *self,
	const gchar          *event_id,
	LatticeUrlPreview    *preview
);

LatticePoll *
lattice_timeline_model_lookup_poll(
	LatticeTimelineModel *self,
	const gchar          *event_id
);

void
lattice_timeline_model_set_game(
	LatticeTimelineModel *self,
	LatticeGame          *game
);

LatticeGame *
lattice_timeline_model_lookup_game(
	LatticeTimelineModel *self,
	const gchar          *event_id
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_MODEL_H */
