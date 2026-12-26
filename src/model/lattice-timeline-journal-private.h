/* lattice-timeline-journal-private.h - what a timeline model was fed
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TIMELINE_JOURNAL_PRIVATE_H
#define LATTICE_TIMELINE_JOURNAL_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-timeline-journal-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

/* One change of a timeline model, as its mutators take it. */
typedef enum
{
	LATTICE_TIMELINE_OP_APPEND,       /* data */
	LATTICE_TIMELINE_OP_PREPEND,      /* data */
	LATTICE_TIMELINE_OP_ECHO,         /* data */
	LATTICE_TIMELINE_OP_SEND_STATE,   /* id: the transaction, state */
	LATTICE_TIMELINE_OP_SEND_FAILED,  /* id: the transaction, text: why */
	LATTICE_TIMELINE_OP_REMOVE_ECHO,  /* id: the transaction */
	LATTICE_TIMELINE_OP_REPLACE,      /* data */
	LATTICE_TIMELINE_OP_REMOVE,       /* id: the event */
	LATTICE_TIMELINE_OP_FULLY_READ,   /* id: the event, or NULL */
	LATTICE_TIMELINE_OP_RECEIPT,      /* id: the event or NULL, text: who */
	LATTICE_TIMELINE_OP_CLEAR,
	LATTICE_TIMELINE_OP_THREAD,       /* object: a LatticeThread */
	LATTICE_TIMELINE_OP_POLL,         /* object: a LatticePoll */
	LATTICE_TIMELINE_OP_PREVIEW,      /* id: the event, object: a LatticeUrlPreview */
	LATTICE_TIMELINE_OP_GAME,         /* object: a LatticeGame, state: fed from there on is
	                                   * new, text: not NULL when its secrets are, too */
	LATTICE_TIMELINE_OP_HELD          /* id: the transaction, state: a LatticeHeldState */
} LatticeTimelineOp;

typedef struct
{
	LatticeTimelineOp       op;
	const LatticeEventData *data;
	const gchar            *id;
	const gchar            *text;
	gint                    state;
	GObject                *object;
} LatticeTimelineChange;

typedef void (*LatticeTimelineObserver)(const LatticeTimelineChange *change, gpointer user_data);

typedef struct _LatticeTimelineJournal LatticeTimelineJournal;

/* Whether models made from now on keep a journal (the daemon turns it on). */
G_GNUC_INTERNAL void
lattice_timeline_journal_set_enabled(
	gboolean enabled
);

G_GNUC_INTERNAL gboolean
lattice_timeline_journal_get_enabled(void);

G_GNUC_INTERNAL LatticeTimelineJournal *
lattice_timeline_journal_new(void);

G_GNUC_INTERNAL void
lattice_timeline_journal_free(
	LatticeTimelineJournal *self
);

G_GNUC_INTERNAL void
lattice_timeline_journal_set_observer(
	LatticeTimelineJournal  *self,
	LatticeTimelineObserver  observer,
	gpointer                 user_data
);

G_GNUC_INTERNAL void
lattice_timeline_journal_record(
	LatticeTimelineJournal      *self,
	const LatticeTimelineChange *change
);

G_GNUC_INTERNAL void
lattice_timeline_journal_replay(
	LatticeTimelineJournal  *self,
	LatticeTimelineObserver  observer,
	gpointer                 user_data
);

/* The model's journal, or NULL when it keeps none. */
G_GNUC_INTERNAL LatticeTimelineJournal *
lattice_timeline_model_get_journal_internal(
	LatticeTimelineModel *self
);

/* Feeds one change to a model through its own mutators. */
G_GNUC_INTERNAL void
lattice_timeline_model_apply_change_internal(
	LatticeTimelineModel        *self,
	const LatticeTimelineChange *change
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_JOURNAL_PRIVATE_H */
