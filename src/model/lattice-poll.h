/* lattice-poll.h - a poll (MSC3381) as the frontends draw it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_POLL_H
#define LATTICE_POLL_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_POLL_MIN_ANSWERS:
 *
 * The fewest answers a new poll may have.
 */
#define LATTICE_POLL_MIN_ANSWERS (2)

/**
 * LATTICE_POLL_MAX_ANSWERS:
 *
 * The most answers a poll may have (MSC3381).
 */
#define LATTICE_POLL_MAX_ANSWERS (20)

/**
 * LATTICE_POLL_MAX_QUESTION:
 *
 * The longest question of a new poll, in characters.
 */
#define LATTICE_POLL_MAX_QUESTION (340)

/**
 * LATTICE_POLL_MAX_ANSWER:
 *
 * The longest answer of a new poll, in characters.
 */
#define LATTICE_POLL_MAX_ANSWER (200)

/**
 * LatticePollKind:
 * @LATTICE_POLL_KIND_DISCLOSED: results are shown while the poll runs
 * @LATTICE_POLL_KIND_UNDISCLOSED: results are hidden until it ends
 *
 * Whether a poll shows its results while it runs.  Append-only.
 */
typedef enum
{
	LATTICE_POLL_KIND_DISCLOSED,
	LATTICE_POLL_KIND_UNDISCLOSED
} LatticePollKind;

GType
lattice_poll_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_POLL_KIND (lattice_poll_kind_get_type ())

/**
 * LatticePollAction:
 * @LATTICE_POLL_ACTION_START: send a new poll (the #LatticePoll is a draft
 *   without an event id)
 * @LATTICE_POLL_ACTION_VOTE: vote, change the vote or withdraw it (an
 *   empty selection)
 * @LATTICE_POLL_ACTION_END: end the poll
 *
 * What #LatticeChatController::poll asks the account to send.
 * Append-only.
 */
typedef enum
{
	LATTICE_POLL_ACTION_START,
	LATTICE_POLL_ACTION_VOTE,
	LATTICE_POLL_ACTION_END
} LatticePollAction;

GType
lattice_poll_action_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_POLL_ACTION (lattice_poll_action_get_type ())

/* ── LatticePollAnswer ───────────────────────────────────────────────── */

#define LATTICE_TYPE_POLL_ANSWER (lattice_poll_answer_get_type ())

G_DECLARE_FINAL_TYPE(LatticePollAnswer, lattice_poll_answer, LATTICE, POLL_ANSWER, GObject)

const gchar *
lattice_poll_answer_get_id(
	LatticePollAnswer *self
);

const gchar *
lattice_poll_answer_get_text(
	LatticePollAnswer *self
);

guint
lattice_poll_answer_get_count(
	LatticePollAnswer *self
);

gboolean
lattice_poll_answer_get_selected(
	LatticePollAnswer *self
);

gboolean
lattice_poll_answer_get_winning(
	LatticePollAnswer *self
);

guint
lattice_poll_answer_get_percent(
	LatticePollAnswer *self
);

/* ── LatticePoll ─────────────────────────────────────────────────────── */

#define LATTICE_TYPE_POLL (lattice_poll_get_type ())

G_DECLARE_FINAL_TYPE(LatticePoll, lattice_poll, LATTICE, POLL, GObject)

LatticePoll *
lattice_poll_new(
	const gchar     *event_id,
	const gchar     *sender,
	const gchar     *question,
	LatticePollKind  kind,
	guint            max_selections
);

gboolean
lattice_poll_add_answer(
	LatticePoll *self,
	const gchar *answer_id,
	const gchar *text
);

const gchar *
lattice_poll_get_event_id(
	LatticePoll *self
);

const gchar *
lattice_poll_get_sender(
	LatticePoll *self
);

const gchar *
lattice_poll_get_question(
	LatticePoll *self
);

LatticePollKind
lattice_poll_get_kind(
	LatticePoll *self
);

guint
lattice_poll_get_max_selections(
	LatticePoll *self
);

GListModel *
lattice_poll_get_answers(
	LatticePoll *self
);

LatticePollAnswer *
lattice_poll_lookup_answer(
	LatticePoll *self,
	const gchar *answer_id
);

guint
lattice_poll_get_n_voters(
	LatticePoll *self
);

gboolean
lattice_poll_get_ended(
	LatticePoll *self
);

gboolean
lattice_poll_get_results_visible(
	LatticePoll *self
);

gboolean
lattice_poll_get_can_end(
	LatticePoll *self
);

gchar **
lattice_poll_dup_own_selections(
	LatticePoll *self
);

gboolean
lattice_poll_get_has_voted(
	LatticePoll *self
);

/* setters for sources (the sync bridge, the demo, tests) */

void
lattice_poll_set_answer_count(
	LatticePoll *self,
	const gchar *answer_id,
	guint        count
);

void
lattice_poll_set_own_selections(
	LatticePoll        *self,
	const gchar * const *answer_ids
);

void
lattice_poll_set_state(
	LatticePoll *self,
	guint        n_voters,
	gboolean     ended,
	gboolean     results_visible
);

void
lattice_poll_set_can_end(
	LatticePoll *self,
	gboolean     can_end
);

/* decisions both frontends share */

gboolean
lattice_poll_can_vote(
	LatticePoll *self
);

gchar **
lattice_poll_toggle_selection(
	LatticePoll  *self,
	const gchar  *answer_id,
	GError      **error
);

gchar *
lattice_poll_dup_answer_label(
	LatticePoll       *self,
	LatticePollAnswer *answer
);

gchar *
lattice_poll_dup_summary(
	LatticePoll *self
);

gchar *
lattice_poll_format_bar(
	guint percent,
	guint width
);

gboolean
lattice_poll_check_new(
	const gchar         *question,
	const gchar * const *answers,
	guint                max_selections,
	GError             **error
);

G_END_DECLS

#endif /* LATTICE_POLL_H */
