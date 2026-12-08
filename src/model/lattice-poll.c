/* lattice-poll.c - a poll (MSC3381) as the frontends draw it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticePoll is live: the source that made it (the sync bridge from
 * matrix-glib's MatrixPollTally, the offline demo, a test) updates it in
 * place and it emits ::changed; the timeline model re-announces the poll's
 * row, so both frontends redraw without knowing where votes come from.
 *
 * Every decision a frontend would otherwise make lives here:
 *
 *   - which selection a click on an answer makes (a single-choice poll
 *     replaces the vote; a multiple-choice poll toggles, up to
 *     max_selections), and whether voting is allowed at all (not after
 *     the poll ended);
 *   - what an answer's label says: counts and percentages only while the
 *     results are visible (undisclosed polls hide them until they end,
 *     MatrixPollTally's rule);
 *   - the summary line under the poll, the winners of an ended poll and
 *     a text bar for the terminal;
 *   - whether a new poll is valid (question, 2..20 unique answers,
 *     max selections within range).
 *
 * The question and answer texts come from the poll's sender and are
 * untrusted: they are made valid UTF-8, stripped of control and bidi
 * characters and bounded here.  Frontends escape them like any text.
 */

#include "lattice.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

/* Longest question / answer kept from the network, in characters. */
#define POLL_TEXT_MAX (512)

/* Longest answer id kept. */
#define POLL_ID_MAX (128)

GType
lattice_poll_kind_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_POLL_KIND_DISCLOSED, "LATTICE_POLL_KIND_DISCLOSED", "disclosed" },
		{ LATTICE_POLL_KIND_UNDISCLOSED, "LATTICE_POLL_KIND_UNDISCLOSED", "undisclosed" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticePollKind"), values));
	return type_id;
}

GType
lattice_poll_action_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_POLL_ACTION_START, "LATTICE_POLL_ACTION_START", "start" },
		{ LATTICE_POLL_ACTION_VOTE, "LATTICE_POLL_ACTION_VOTE", "vote" },
		{ LATTICE_POLL_ACTION_END, "LATTICE_POLL_ACTION_END", "end" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticePollAction"), values));
	return type_id;
}

/* Untrusted text: valid UTF-8, one line, no controls, bounded. */
static gchar *
clean_text(
	const gchar *text,
	guint        max_chars
){
	g_autofree gchar *valid = NULL;
	gchar *clean;
	gchar *p;

	if (text == NULL)
		return g_strdup("");
	valid = g_utf8_make_valid(text, -1);
	for (p = valid; *p != '\0'; p++)
	{
		if (*p == '\n' || *p == '\r' || *p == '\t')
			*p = ' ';
	}
	clean = lattice_rich_strip_controls(valid, -1);
	g_strstrip(clean);
	if (g_utf8_strlen(clean, -1) > (glong)max_chars)
	{
		gchar *cut;

		cut = g_utf8_substring(clean, 0, max_chars);
		g_free(clean);
		clean = cut;
	}
	return clean;
}

/* ── LatticePollAnswer ───────────────────────────────────────────────── */

/**
 * LatticePollAnswer:
 *
 * One answer of a #LatticePoll with its current tally.
 */
struct _LatticePollAnswer
{
	GObject   parent_instance;

	gchar    *id;
	gchar    *text;
	guint     count;
	gboolean  selected;
	gboolean  winning;
	guint     percent;
};

G_DEFINE_FINAL_TYPE(LatticePollAnswer, lattice_poll_answer, G_TYPE_OBJECT)

static void
lattice_poll_answer_finalize(
	GObject *object
){
	LatticePollAnswer *self;

	self = LATTICE_POLL_ANSWER(object);
	g_free(self->id);
	g_free(self->text);
	G_OBJECT_CLASS(lattice_poll_answer_parent_class)->finalize(object);
}

static void
lattice_poll_answer_class_init(
	LatticePollAnswerClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_poll_answer_finalize;
}

static void
lattice_poll_answer_init(
	LatticePollAnswer *self
){
	(void)self;
}

/**
 * lattice_poll_answer_get_id:
 * @self: a #LatticePollAnswer
 *
 * Returns: the answer id (what a vote names)
 */
const gchar *
lattice_poll_answer_get_id(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), NULL);
	return self->id;
}

/**
 * lattice_poll_answer_get_text:
 * @self: a #LatticePollAnswer
 *
 * Returns: the answer as plain text (cleaned)
 */
const gchar *
lattice_poll_answer_get_text(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), NULL);
	return self->text;
}

/**
 * lattice_poll_answer_get_count:
 * @self: a #LatticePollAnswer
 *
 * Returns: the votes for this answer (0 while results are hidden)
 */
guint
lattice_poll_answer_get_count(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), 0);
	return self->count;
}

/**
 * lattice_poll_answer_get_selected:
 * @self: a #LatticePollAnswer
 *
 * Returns: whether the own user's current vote includes this answer
 */
gboolean
lattice_poll_answer_get_selected(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), FALSE);
	return self->selected;
}

/**
 * lattice_poll_answer_get_winning:
 * @self: a #LatticePollAnswer
 *
 * Returns: whether the poll ended with this answer among the most voted
 */
gboolean
lattice_poll_answer_get_winning(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), FALSE);
	return self->winning;
}

/**
 * lattice_poll_answer_get_percent:
 * @self: a #LatticePollAnswer
 *
 * Returns: the share of voters who chose this answer, 0..100 (0 while
 *   results are hidden)
 */
guint
lattice_poll_answer_get_percent(
	LatticePollAnswer *self
){
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(self), 0);
	return self->percent;
}

/* ── LatticePoll ─────────────────────────────────────────────────────── */

/**
 * LatticePoll:
 *
 * A live poll: question, answers and tally.
 */
struct _LatticePoll
{
	GObject          parent_instance;

	gchar           *event_id;
	gchar           *sender;
	gchar           *question;
	LatticePollKind  kind;
	guint            max_selections;  /* as asked, at least 1 */
	GListStore      *answers;       /* LatticePollAnswer */
	GHashTable      *counts;        /* answer id -> GUINT count (raw, kept while hidden) */
	GPtrArray       *own;           /* gchar*: the own selection, in order */
	guint            n_voters;
	gboolean         ended;
	gboolean         results_visible;
	gboolean         can_end;
};

G_DEFINE_FINAL_TYPE(LatticePoll, lattice_poll, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_poll_finalize(
	GObject *object
){
	LatticePoll *self;

	self = LATTICE_POLL(object);
	g_free(self->event_id);
	g_free(self->sender);
	g_free(self->question);
	g_object_unref(self->answers);
	g_hash_table_unref(self->counts);
	g_ptr_array_unref(self->own);
	G_OBJECT_CLASS(lattice_poll_parent_class)->finalize(object);
}

static void
lattice_poll_class_init(
	LatticePollClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_poll_finalize;

	/**
	 * LatticePoll::changed:
	 * @self: the poll
	 *
	 * The tally, the own vote or the poll's state changed.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                       NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_poll_init(
	LatticePoll *self
){
	self->answers = g_list_store_new(LATTICE_TYPE_POLL_ANSWER);
	self->counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->own = g_ptr_array_new_with_free_func(g_free);
	self->max_selections = 1;
}

/*
 * recompute:
 *
 * Derives every answer's shown count, percentage, selection and winner
 * flag from the raw state; emits ::changed when something differs.
 */
static void
recompute(
	LatticePoll *self,
	gboolean     force
){
	guint i;
	guint n;
	guint best;
	gboolean changed;

	changed = force;
	n = g_list_model_get_n_items(G_LIST_MODEL(self->answers));
	best = 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePollAnswer) a = g_list_model_get_item(G_LIST_MODEL(self->answers), i);

		best = MAX(best, GPOINTER_TO_UINT(g_hash_table_lookup(self->counts, a->id)));
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePollAnswer) a = g_list_model_get_item(G_LIST_MODEL(self->answers), i);
		guint raw;
		guint count;
		guint percent;
		gboolean selected;
		gboolean winning;
		guint j;

		raw = GPOINTER_TO_UINT(g_hash_table_lookup(self->counts, a->id));
		count = self->results_visible ? raw : 0;
		percent = (self->results_visible && self->n_voters > 0) ? MIN(100u, (raw * 100 + self->n_voters / 2) /
		                                                              self->n_voters)
		                                                        : 0;
		winning = self->ended && self->results_visible && best > 0 && raw == best;
		selected = FALSE;
		for (j = 0; j < self->own->len; j++)
		{
			if (g_strcmp0(self->own->pdata[j], a->id) == 0)
				selected = TRUE;
		}
		if (count != a->count || percent != a->percent || selected != a->selected || winning != a->winning)
		{
			a->count = count;
			a->percent = percent;
			a->selected = selected;
			a->winning = winning;
			changed = TRUE;
		}
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_poll_new:
 * @event_id: (nullable): the poll start event (%NULL for a draft)
 * @sender: (nullable): who started the poll
 * @question: the question (untrusted: cleaned)
 * @kind: disclosed or undisclosed
 * @max_selections: how many answers one vote may name (at least 1)
 *
 * A poll without answers; add them with lattice_poll_add_answer().
 *
 * Returns: (transfer full): the poll
 */
LatticePoll *
lattice_poll_new(
	const gchar     *event_id,
	const gchar     *sender,
	const gchar     *question,
	LatticePollKind  kind,
	guint            max_selections
){
	LatticePoll *self;

	self = g_object_new(LATTICE_TYPE_POLL, NULL);
	self->event_id = g_strdup(event_id);
	self->sender = g_strdup(sender);
	self->question = clean_text(question, POLL_TEXT_MAX);
	self->kind = (kind == LATTICE_POLL_KIND_UNDISCLOSED) ? kind : LATTICE_POLL_KIND_DISCLOSED;
	self->max_selections = MAX(max_selections, 1u);
	/* a disclosed poll shows its results until a source says otherwise */
	self->results_visible = (self->kind == LATTICE_POLL_KIND_DISCLOSED);
	return self;
}

/**
 * lattice_poll_add_answer:
 * @self: a #LatticePoll
 * @answer_id: the answer id
 * @text: the answer (untrusted: cleaned)
 *
 * Appends an answer.  Empty or duplicate ids, and answers beyond
 * %LATTICE_POLL_MAX_ANSWERS, are refused.
 *
 * Returns: whether the answer was added
 */
gboolean
lattice_poll_add_answer(
	LatticePoll *self,
	const gchar *answer_id,
	const gchar *text
){
	LatticePollAnswer *answer;

	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	if (answer_id == NULL || *answer_id == '\0' || strlen(answer_id) > POLL_ID_MAX ||
	    !g_utf8_validate(answer_id, -1, NULL) || lattice_poll_lookup_answer(self, answer_id) != NULL ||
	    g_list_model_get_n_items(G_LIST_MODEL(self->answers)) >= LATTICE_POLL_MAX_ANSWERS)
		return FALSE;
	answer = g_object_new(LATTICE_TYPE_POLL_ANSWER, NULL);
	answer->id = g_strdup(answer_id);
	answer->text = clean_text(text, POLL_TEXT_MAX);
	g_list_store_append(self->answers, answer);
	g_object_unref(answer);
	recompute(self, TRUE);
	return TRUE;
}

/**
 * lattice_poll_get_event_id:
 * @self: a #LatticePoll
 *
 * Returns: (nullable): the poll start event id
 */
const gchar *
lattice_poll_get_event_id(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	return self->event_id;
}

/**
 * lattice_poll_get_sender:
 * @self: a #LatticePoll
 *
 * Returns: (nullable): who started the poll
 */
const gchar *
lattice_poll_get_sender(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	return self->sender;
}

/**
 * lattice_poll_get_question:
 * @self: a #LatticePoll
 *
 * Returns: the question as plain text
 */
const gchar *
lattice_poll_get_question(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	return self->question;
}

/**
 * lattice_poll_get_kind:
 * @self: a #LatticePoll
 *
 * Returns: disclosed or undisclosed
 */
LatticePollKind
lattice_poll_get_kind(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), LATTICE_POLL_KIND_DISCLOSED);
	return self->kind;
}

/**
 * lattice_poll_get_max_selections:
 * @self: a #LatticePoll
 *
 * Returns: how many answers one vote may name
 */
guint
lattice_poll_get_max_selections(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), 1);
	/* never more than there are answers (MSC3381 clamps it too) */
	return CLAMP(self->max_selections, 1u, MAX(g_list_model_get_n_items(G_LIST_MODEL(self->answers)), 1u));
}

/**
 * lattice_poll_get_answers:
 * @self: a #LatticePoll
 *
 * Returns: (transfer none): a #GListModel of #LatticePollAnswer
 */
GListModel *
lattice_poll_get_answers(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	return G_LIST_MODEL(self->answers);
}

/**
 * lattice_poll_lookup_answer:
 * @self: a #LatticePoll
 * @answer_id: an answer id
 *
 * Returns: (transfer none) (nullable): the answer
 */
LatticePollAnswer *
lattice_poll_lookup_answer(
	LatticePoll *self,
	const gchar *answer_id
){
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->answers));
	for (i = 0; answer_id != NULL && i < n; i++)
	{
		LatticePollAnswer *a = g_list_model_get_item(G_LIST_MODEL(self->answers), i);

		g_object_unref(a); /* the store keeps it alive */
		if (g_strcmp0(a->id, answer_id) == 0)
			return a;
	}
	return NULL;
}

/**
 * lattice_poll_get_n_voters:
 * @self: a #LatticePoll
 *
 * Returns: how many people voted (always known, even while hidden)
 */
guint
lattice_poll_get_n_voters(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), 0);
	return self->n_voters;
}

/**
 * lattice_poll_get_ended:
 * @self: a #LatticePoll
 *
 * Returns: whether the poll has ended
 */
gboolean
lattice_poll_get_ended(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	return self->ended;
}

/**
 * lattice_poll_get_results_visible:
 * @self: a #LatticePoll
 *
 * Returns: whether counts may be shown (undisclosed polls: only once
 *   ended)
 */
gboolean
lattice_poll_get_results_visible(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	return self->results_visible;
}

/**
 * lattice_poll_get_can_end:
 * @self: a #LatticePoll
 *
 * Returns: whether the own user may end the poll (its creator, or
 *   someone allowed to redact other people's events) and it still runs
 */
gboolean
lattice_poll_get_can_end(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	return self->can_end && !self->ended && self->event_id != NULL;
}

/**
 * lattice_poll_dup_own_selections:
 * @self: a #LatticePoll
 *
 * Returns: (transfer full): the answer ids of the own current vote
 *   (empty when not voted)
 */
gchar **
lattice_poll_dup_own_selections(
	LatticePoll *self
){
	GStrvBuilder *b;
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	b = g_strv_builder_new();
	for (i = 0; i < self->own->len; i++)
		g_strv_builder_add(b, self->own->pdata[i]);
	out = g_strv_builder_end(b);
	g_strv_builder_unref(b);
	return out;
}

/**
 * lattice_poll_get_has_voted:
 * @self: a #LatticePoll
 *
 * Returns: whether the own user has a current vote
 */
gboolean
lattice_poll_get_has_voted(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	return self->own->len > 0;
}

/**
 * lattice_poll_set_answer_count:
 * @self: a #LatticePoll
 * @answer_id: an answer id
 * @count: its votes
 *
 * For sources: the raw tally of one answer (kept even while results are
 * hidden; shown only when lattice_poll_get_results_visible()).
 */
void
lattice_poll_set_answer_count(
	LatticePoll *self,
	const gchar *answer_id,
	guint        count
){
	g_return_if_fail(LATTICE_IS_POLL(self));
	if (lattice_poll_lookup_answer(self, answer_id) == NULL)
		return;
	if (GPOINTER_TO_UINT(g_hash_table_lookup(self->counts, answer_id)) == count &&
	    g_hash_table_contains(self->counts, answer_id))
		return;
	g_hash_table_replace(self->counts, g_strdup(answer_id), GUINT_TO_POINTER(count));
	recompute(self, FALSE);
}

/**
 * lattice_poll_set_own_selections:
 * @self: a #LatticePoll
 * @answer_ids: (nullable) (array zero-terminated=1): the own vote, or
 *   %NULL / empty for none
 *
 * For sources: the own user's current vote.  Unknown ids are ignored.
 */
void
lattice_poll_set_own_selections(
	LatticePoll         *self,
	const gchar * const *answer_ids
){
	guint i;
	gboolean same;
	g_autoptr(GPtrArray) next = NULL;

	g_return_if_fail(LATTICE_IS_POLL(self));
	next = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; answer_ids != NULL && answer_ids[i] != NULL; i++)
	{
		if (lattice_poll_lookup_answer(self, answer_ids[i]) != NULL &&
		    !g_ptr_array_find_with_equal_func(next, answer_ids[i], g_str_equal, NULL))
			g_ptr_array_add(next, g_strdup(answer_ids[i]));
	}
	same = next->len == self->own->len;
	for (i = 0; same && i < next->len; i++)
		same = g_strcmp0(next->pdata[i], self->own->pdata[i]) == 0;
	if (same)
		return;
	g_ptr_array_unref(self->own);
	self->own = g_steal_pointer(&next);
	recompute(self, TRUE);
}

/**
 * lattice_poll_set_state:
 * @self: a #LatticePoll
 * @n_voters: how many people voted
 * @ended: whether the poll ended
 * @results_visible: whether counts may be shown
 *
 * For sources: the poll's overall state.
 */
void
lattice_poll_set_state(
	LatticePoll *self,
	guint        n_voters,
	gboolean     ended,
	gboolean     results_visible
){
	g_return_if_fail(LATTICE_IS_POLL(self));
	if (self->n_voters == n_voters && self->ended == !!ended && self->results_visible == !!results_visible)
		return;
	self->n_voters = n_voters;
	self->ended = !!ended;
	self->results_visible = !!results_visible;
	recompute(self, TRUE);
}

/**
 * lattice_poll_set_can_end:
 * @self: a #LatticePoll
 * @can_end: whether the own user may end it
 *
 * For sources: the creator, or someone with the power to redact others,
 * may end a poll (MSC3381).
 */
void
lattice_poll_set_can_end(
	LatticePoll *self,
	gboolean     can_end
){
	g_return_if_fail(LATTICE_IS_POLL(self));
	if (self->can_end == !!can_end)
		return;
	self->can_end = !!can_end;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_poll_can_vote:
 * @self: a #LatticePoll
 *
 * Returns: whether a vote can be cast or changed (a sent poll that has
 *   not ended)
 */
gboolean
lattice_poll_can_vote(
	LatticePoll *self
){
	g_return_val_if_fail(LATTICE_IS_POLL(self), FALSE);
	return !self->ended && self->event_id != NULL;
}

/**
 * lattice_poll_toggle_selection:
 * @self: a #LatticePoll
 * @answer_id: the answer the user clicked
 * @error: return location for a #GError
 *
 * The vote a click makes: in a single-choice poll the clicked answer
 * replaces the vote; in a multiple-choice poll it is added or removed
 * (removing the last one leaves an empty selection, which withdraws the
 * vote).  Adding beyond max_selections, an unknown answer or an ended
 * poll is refused.
 *
 * Returns: (transfer full) (nullable): the answer ids to send, or %NULL
 *   with %LATTICE_ERROR_INVALID (or %LATTICE_ERROR_DENIED when the poll
 *   ended)
 */
gchar **
lattice_poll_toggle_selection(
	LatticePoll  *self,
	const gchar  *answer_id,
	GError      **error
){
	GStrvBuilder *b;
	gchar **out;
	gboolean present;
	guint i;

	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	if (!lattice_poll_can_vote(self))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "This poll has ended");
		return NULL;
	}
	if (lattice_poll_lookup_answer(self, answer_id) == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "No such answer");
		return NULL;
	}
	b = g_strv_builder_new();
	if (lattice_poll_get_max_selections(self) <= 1)
	{
		g_strv_builder_add(b, answer_id);
		out = g_strv_builder_end(b);
		g_strv_builder_unref(b);
		return out;
	}
	present = FALSE;
	for (i = 0; i < self->own->len; i++)
	{
		if (g_strcmp0(self->own->pdata[i], answer_id) == 0)
			present = TRUE;
		else
			g_strv_builder_add(b, self->own->pdata[i]);
	}
	if (!present)
	{
		if (self->own->len >= lattice_poll_get_max_selections(self))
		{
			g_strv_builder_unref(b);
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Choose at most %u answers",
			            lattice_poll_get_max_selections(self));
			return NULL;
		}
		g_strv_builder_add(b, answer_id);
	}
	out = g_strv_builder_end(b);
	g_strv_builder_unref(b);
	return out;
}

/* "1 vote" / "3 votes" */
static gchar *
votes_text(
	guint n
){
	return g_strdup_printf(n == 1 ? "%u vote" : "%u votes", n);
}

/**
 * lattice_poll_dup_answer_label:
 * @self: a #LatticePoll
 * @answer: one of its answers
 *
 * The answer as a row shows it: its text, then the count and the share
 * of voters while results are visible ("Pizza · 3 votes (60%)").
 *
 * Returns: (transfer full): plain text
 */
gchar *
lattice_poll_dup_answer_label(
	LatticePoll       *self,
	LatticePollAnswer *answer
){
	g_autofree gchar *votes = NULL;

	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	g_return_val_if_fail(LATTICE_IS_POLL_ANSWER(answer), NULL);
	if (!self->results_visible)
		return g_strdup(answer->text);
	votes = votes_text(answer->count);
	return g_strdup_printf("%s · %s (%u%%)", answer->text, votes, answer->percent);
}

/**
 * lattice_poll_dup_summary:
 * @self: a #LatticePoll
 *
 * The line under the answers: "Final results · 5 votes", "3 votes ·
 * results when the poll ends", "No votes yet", plus whether the own user
 * voted and how many answers a vote may name.
 *
 * Returns: (transfer full): plain text
 */
gchar *
lattice_poll_dup_summary(
	LatticePoll *self
){
	GString *s;
	g_autofree gchar *votes = NULL;

	g_return_val_if_fail(LATTICE_IS_POLL(self), NULL);
	s = g_string_new(NULL);
	votes = (self->n_voters == 0) ? g_strdup("No votes yet") : votes_text(self->n_voters);
	if (self->ended)
		g_string_append_printf(s, "Final results · %s", votes);
	else
	{
		g_string_append(s, votes);
		if (!self->results_visible)
			g_string_append(s, " · results when the poll ends");
		if (self->own->len > 0)
			g_string_append(s, " · you voted");
		if (lattice_poll_get_max_selections(self) > 1)
			g_string_append_printf(s, " · choose up to %u", lattice_poll_get_max_selections(self));
	}
	return g_string_free(s, FALSE);
}

/**
 * lattice_poll_format_bar:
 * @percent: 0..100
 * @width: the bar's width in cells
 *
 * A text bar for terminals: full blocks for the share, light shade for
 * the rest ("█████░░░░░").
 *
 * Returns: (transfer full): the bar (UTF-8, @width cells)
 */
gchar *
lattice_poll_format_bar(
	guint percent,
	guint width
){
	GString *s;
	guint filled;
	guint i;

	percent = MIN(percent, 100u);
	width = MIN(width, 200u);
	filled = (percent * width + 50) / 100;
	s = g_string_new(NULL);
	for (i = 0; i < width; i++)
		g_string_append(s, i < filled ? "█" : "░");
	return g_string_free(s, FALSE);
}

/**
 * lattice_poll_check_new:
 * @question: the question
 * @answers: (array zero-terminated=1): the answers
 * @max_selections: how many answers one vote may name
 * @error: return location for a #GError
 *
 * Whether a new poll may be sent: a non-empty question of at most
 * %LATTICE_POLL_MAX_QUESTION characters; %LATTICE_POLL_MIN_ANSWERS to
 * %LATTICE_POLL_MAX_ANSWERS non-empty, distinct answers of at most
 * %LATTICE_POLL_MAX_ANSWER characters; 1 <= @max_selections <= answers.
 *
 * Returns: %TRUE when valid, else %FALSE with %LATTICE_ERROR_INVALID and
 *   a message to show
 */
gboolean
lattice_poll_check_new(
	const gchar         *question,
	const gchar * const *answers,
	guint                max_selections,
	GError             **error
){
	g_autoptr(GHashTable) seen = NULL;
	g_autofree gchar *trimmed = NULL;
	guint n;

	if (question != NULL && g_utf8_validate(question, -1, NULL))
		trimmed = g_strstrip(g_strdup(question));
	if (trimmed == NULL || *trimmed == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "A poll needs a question");
		return FALSE;
	}
	if (g_utf8_strlen(question, -1) > LATTICE_POLL_MAX_QUESTION)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The question is longer than %d characters",
		            LATTICE_POLL_MAX_QUESTION);
		return FALSE;
	}
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (n = 0; answers != NULL && answers[n] != NULL; n++)
	{
		g_autofree gchar *t = NULL;

		if (!g_utf8_validate(answers[n], -1, NULL))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "An answer is not valid text");
			return FALSE;
		}
		t = g_strstrip(g_strdup(answers[n]));
		if (*t == '\0')
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Answers cannot be empty");
			return FALSE;
		}
		if (g_utf8_strlen(t, -1) > LATTICE_POLL_MAX_ANSWER)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "An answer is longer than %d characters",
			            LATTICE_POLL_MAX_ANSWER);
			return FALSE;
		}
		if (!g_hash_table_add(seen, g_utf8_casefold(t, -1)))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Answers must be different");
			return FALSE;
		}
	}
	if (n < LATTICE_POLL_MIN_ANSWERS || n > LATTICE_POLL_MAX_ANSWERS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "A poll needs %d to %d answers",
		            LATTICE_POLL_MIN_ANSWERS, LATTICE_POLL_MAX_ANSWERS);
		return FALSE;
	}
	if (max_selections < 1 || max_selections > n)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Choose between 1 and %u answers per vote", n);
		return FALSE;
	}
	return TRUE;
}
