/* lattice-minibuffer.c - the minibuffer: prompts, completion, echo area
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The toolkit-neutral state of the minibuffer at the bottom of a window,
 * as gsurf has it (and Emacs): the GTK and terminal frontends only draw
 * it (following ::changed and the getters) and hand it keys.
 *
 *   - Prompts (lattice_minibuffer_read()): a prompt, an input line with
 *     a cursor, candidates narrowed as you type (lattice_fuzzy_match():
 *     orderless, the matched characters for highlighting), the selected
 *     one.  Candidates are fixed, or computed from the input by a
 *     completer (file names: lattice_minibuffer_complete_files()).
 *     A prompt may also have a note (lattice_minibuffer_set_note(): what
 *     a search covered) and actions (LATTICE_CANDIDATE_ACTION, last in
 *     the candidates): rows that do something while the prompt stays
 *     open, drawn under the matches and the note, always in view.
 *   - The echo area (lattice_minibuffer_echo()): a half-typed key
 *     sequence and every key that may follow (which-key).
 *   - Messages (lattice_minibuffer_message()): "Wrote ~/chat.org",
 *     "C-x C-z is undefined", for three seconds.
 *
 * Keys while a prompt is open (lattice_minibuffer_handle_key()):
 *   printable keys and SPC type; DEL, Delete / C-d delete; Left / C-b,
 *   Right / C-f, Home / C-a, End / C-e move; C-K deletes to the end; C-u
 *   clears; C-w and M-DEL delete a word (a path component counts); TAB
 *   completes (the selected candidate; a directory: descend into it);
 *   C-j / C-n / Down and C-k / C-p / Up move the selection (C-j / C-k as
 *   Doom's vertico), Page_Down / C-v and Page_Up / M-v by ten, M-< and
 *   M-> to the ends (with actions below the list, up from the first row
 *   goes to the last action and down from there to the first row); RET
 *   answers with the selected candidate (on a directory: descend; on an
 *   action: do it, the prompt stays), else the input; M-RET answers with
 *   the input as typed; C-g and ESC cancel.  C-y is the frontend's: it pastes the
 *   clipboard with lattice_minibuffer_insert().
 *
 * Ordering: a label equal to the query first, then labels starting with
 * it, then labels matching it, then candidates matching only through
 * their detail; within each by score, then the shorter label, then the
 * original order.  With nothing typed, the original order.
 */

#include "lattice.h"

#include <string.h>

#define MESSAGE_SECONDS  (3)
#define PAGE_STEP        (10)
#define MAX_FILES        (5000)
#define MAX_INPUT_CHARS  (4096)

struct _LatticeCandidate
{
	LatticeCandidateKind  kind;
	gchar                *label;
	gchar                *detail;
	gchar                *value;
	gchar                *image;   /* mxc:// or an absolute path, or NULL */
};

G_DEFINE_BOXED_TYPE(LatticeCandidate, lattice_candidate, lattice_candidate_copy, lattice_candidate_free)

typedef struct
{
	LatticeCandidate *candidate;   /* in self->candidates */
	GArray           *label_pos;   /* guint */
	GArray           *detail_pos;  /* guint */
	gint              group;
	gint              score;
	guint             order;
} Match;

struct _LatticeMinibuffer
{
	GObject            parent_instance;

	/* the prompt */
	gboolean           open;
	gchar             *prompt;
	GString           *input;
	guint              cursor;         /* characters */
	GPtrArray         *fixed;          /* LatticeCandidate*, or NULL */
	LatticeCompleter   completer;
	gpointer           completer_data;
	GDestroyNotify     completer_destroy;
	GPtrArray         *candidates;     /* LatticeCandidate*: what matches are made of */
	GPtrArray         *matches;        /* Match* */
	gint               selected;
	gboolean           moved;          /* the user (or the prompt) chose the selection */
	gint               anchor;         /* the list row in view while an action is selected */
	gboolean           require_match;
	gchar             *note;           /* a line under the matches, or NULL */
	LatticePromptAction action;
	gpointer           action_data;
	GDestroyNotify     action_destroy;
	LatticePromptDone  done;
	gpointer           done_data;
	GDestroyNotify     done_destroy;

	/* the echo area */
	gchar             *sequence;
	GPtrArray         *echo_hints;     /* LatticeKeyHint* */
	GPtrArray         *prompt_hints;   /* LatticeKeyHint* */

	/* a message */
	gchar             *message;
	guint              message_id;
};

G_DEFINE_FINAL_TYPE(LatticeMinibuffer, lattice_minibuffer, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── enums and candidates ────────────────────────────────────────────── */

GType
lattice_candidate_kind_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_CANDIDATE_PLAIN, "LATTICE_CANDIDATE_PLAIN", "plain" },
		{ LATTICE_CANDIDATE_ROOM, "LATTICE_CANDIDATE_ROOM", "room" },
		{ LATTICE_CANDIDATE_FILE, "LATTICE_CANDIDATE_FILE", "file" },
		{ LATTICE_CANDIDATE_DIRECTORY, "LATTICE_CANDIDATE_DIRECTORY", "directory" },
		{ LATTICE_CANDIDATE_COMMAND, "LATTICE_CANDIDATE_COMMAND", "command" },
		{ LATTICE_CANDIDATE_MESSAGE, "LATTICE_CANDIDATE_MESSAGE", "message" },
		{ LATTICE_CANDIDATE_ACTION, "LATTICE_CANDIDATE_ACTION", "action" },
		{ LATTICE_CANDIDATE_STICKER, "LATTICE_CANDIDATE_STICKER", "sticker" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeCandidateKind"), values));
	return type_id;
}

GType
lattice_minibuffer_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_MINIBUFFER_HIDDEN, "LATTICE_MINIBUFFER_HIDDEN", "hidden" },
		{ LATTICE_MINIBUFFER_ECHO, "LATTICE_MINIBUFFER_ECHO", "echo" },
		{ LATTICE_MINIBUFFER_MESSAGE, "LATTICE_MINIBUFFER_MESSAGE", "message" },
		{ LATTICE_MINIBUFFER_PROMPT, "LATTICE_MINIBUFFER_PROMPT", "prompt" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeMinibufferState"), values));
	return type_id;
}

/**
 * lattice_candidate_new:
 * @kind: what it stands for
 * @label: what is shown and matched
 * @detail: (nullable): shown dimmed after it, matched too (at half weight)
 * @value: (nullable): what choosing it answers with; %NULL: @label
 *
 * Returns: (transfer full): a candidate
 */
LatticeCandidate *
lattice_candidate_new(
	LatticeCandidateKind  kind,
	const gchar          *label,
	const gchar          *detail,
	const gchar          *value
){
	LatticeCandidate *self;

	g_return_val_if_fail(label != NULL, NULL);
	self = g_new0(LatticeCandidate, 1);
	self->kind = kind;
	self->label = g_strdup(label);
	self->detail = g_strdup(detail);
	self->value = g_strdup(value != NULL ? value : label);
	return self;
}

/**
 * lattice_candidate_copy:
 * @self: a #LatticeCandidate
 *
 * Returns: (transfer full): a copy
 */
LatticeCandidate *
lattice_candidate_copy(
	const LatticeCandidate *self
){
	LatticeCandidate *copy;

	g_return_val_if_fail(self != NULL, NULL);
	copy = lattice_candidate_new(self->kind, self->label, self->detail, self->value);
	copy->image = g_strdup(self->image);
	return copy;
}

/**
 * lattice_candidate_free:
 * @self: (nullable): a #LatticeCandidate
 */
void
lattice_candidate_free(
	LatticeCandidate *self
){
	if (self == NULL)
		return;
	g_free(self->label);
	g_free(self->detail);
	g_free(self->value);
	g_free(self->image);
	g_free(self);
}

/**
 * lattice_candidate_get_kind:
 * @self: a #LatticeCandidate
 *
 * Returns: what it stands for
 */
LatticeCandidateKind
lattice_candidate_get_kind(
	const LatticeCandidate *self
){
	g_return_val_if_fail(self != NULL, LATTICE_CANDIDATE_PLAIN);
	return self->kind;
}

/**
 * lattice_candidate_get_label:
 * @self: a #LatticeCandidate
 *
 * Returns: the label
 */
const gchar *
lattice_candidate_get_label(
	const LatticeCandidate *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->label;
}

/**
 * lattice_candidate_get_detail:
 * @self: a #LatticeCandidate
 *
 * Returns: (nullable): the detail
 */
const gchar *
lattice_candidate_get_detail(
	const LatticeCandidate *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->detail;
}

/**
 * lattice_candidate_get_value:
 * @self: a #LatticeCandidate
 *
 * Returns: the value it answers with
 */
const gchar *
lattice_candidate_get_value(
	const LatticeCandidate *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->value;
}

/**
 * lattice_candidate_set_image:
 * @self: a #LatticeCandidate
 * @image: (nullable): a picture to draw beside the label: an `mxc://`
 *   URI or the absolute path of a local file; anything else (a remote
 *   `http(s)://` address above all) is ignored and leaves none
 *
 * A frontend that can draw pictures shows it small; the others show the
 * label alone.  Since 0.51.6.
 */
void
lattice_candidate_set_image(
	LatticeCandidate *self,
	const gchar      *image
){
	g_return_if_fail(self != NULL);
	g_free(self->image);
	self->image = (image != NULL && (g_str_has_prefix(image, "mxc://") || g_path_is_absolute(image)))
	              ? g_strdup(image) : NULL;
}

/**
 * lattice_candidate_get_image:
 * @self: a #LatticeCandidate
 *
 * Returns: (nullable): its picture (`mxc://` or an absolute path), or
 *   %NULL.  Since 0.51.6
 */
const gchar *
lattice_candidate_get_image(
	const LatticeCandidate *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->image;
}

/* ── the object ──────────────────────────────────────────────────────── */

static void
match_free(
	gpointer data
){
	Match *m = data;

	g_array_unref(m->label_pos);
	g_array_unref(m->detail_pos);
	g_free(m);
}

static void
changed(
	LatticeMinibuffer *self
){
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* Forgets the prompt (the callbacks' data is the caller's to destroy). */
static void
clear_prompt(
	LatticeMinibuffer *self
){
	self->open = FALSE;
	g_clear_pointer(&self->prompt, g_free);
	g_string_truncate(self->input, 0);
	self->cursor = 0;
	g_clear_pointer(&self->fixed, g_ptr_array_unref);
	if (self->completer_destroy != NULL && self->completer_data != NULL)
		self->completer_destroy(self->completer_data);
	self->completer = NULL;
	self->completer_data = NULL;
	self->completer_destroy = NULL;
	g_clear_pointer(&self->candidates, g_ptr_array_unref);
	g_ptr_array_set_size(self->matches, 0);
	self->selected = -1;
	self->moved = FALSE;
	self->anchor = 0;
	self->require_match = FALSE;
	g_clear_pointer(&self->note, g_free);
	if (self->action_destroy != NULL && self->action_data != NULL)
		self->action_destroy(self->action_data);
	self->action = NULL;
	self->action_data = NULL;
	self->action_destroy = NULL;
}

static void
lattice_minibuffer_dispose(
	GObject *object
){
	LatticeMinibuffer *self = LATTICE_MINIBUFFER(object);

	if (self->done_destroy != NULL && self->done_data != NULL)
		self->done_destroy(self->done_data);
	self->done = NULL;
	self->done_data = NULL;
	self->done_destroy = NULL;
	if (self->input != NULL)
		clear_prompt(self);
	if (self->message_id != 0)
	{
		g_source_remove(self->message_id);
		self->message_id = 0;
	}
	G_OBJECT_CLASS(lattice_minibuffer_parent_class)->dispose(object);
}

static void
lattice_minibuffer_finalize(
	GObject *object
){
	LatticeMinibuffer *self = LATTICE_MINIBUFFER(object);

	g_string_free(self->input, TRUE);
	g_ptr_array_unref(self->matches);
	g_free(self->sequence);
	g_clear_pointer(&self->echo_hints, g_ptr_array_unref);
	g_ptr_array_unref(self->prompt_hints);
	g_free(self->message);
	G_OBJECT_CLASS(lattice_minibuffer_parent_class)->finalize(object);
}

static void
lattice_minibuffer_class_init(
	LatticeMinibufferClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_minibuffer_dispose;
	object_class->finalize = lattice_minibuffer_finalize;

	/**
	 * LatticeMinibuffer::changed:
	 * @self: the minibuffer
	 *
	 * Anything shown changed: draw it again from the getters.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

/* A hint for the prompt's own keys. */
static void
add_prompt_hint(
	LatticeMinibuffer *self,
	const gchar       *key,
	const gchar       *description
){
	g_ptr_array_add(self->prompt_hints, lattice_key_hint_new(key, description, FALSE));
}

static void
lattice_minibuffer_init(
	LatticeMinibuffer *self
){
	self->input = g_string_new(NULL);
	self->matches = g_ptr_array_new_with_free_func(match_free);
	self->selected = -1;
	self->prompt_hints = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_key_hint_free);
	add_prompt_hint(self, "RET", "accept");
	add_prompt_hint(self, "TAB", "complete");
	add_prompt_hint(self, "C-j/C-k", "move");
	add_prompt_hint(self, "M-RET", "as typed");
	add_prompt_hint(self, "C-g", "cancel");
}

/**
 * lattice_minibuffer_new:
 *
 * Returns: (transfer full): an empty minibuffer (one per window)
 */
LatticeMinibuffer *
lattice_minibuffer_new(void)
{
	return g_object_new(LATTICE_TYPE_MINIBUFFER, NULL);
}

/* ── matching ────────────────────────────────────────────────────────── */

static gint
compare_matches(
	gconstpointer a,
	gconstpointer b
){
	const Match *x = *(const Match * const *)a;
	const Match *y = *(const Match * const *)b;
	glong lx;
	glong ly;

	if (x->group != y->group)
		return x->group - y->group;
	if (x->score != y->score)
		return y->score - x->score;
	lx = g_utf8_strlen(x->candidate->label, -1);
	ly = g_utf8_strlen(y->candidate->label, -1);
	if (lx != ly)
		return lx < ly ? -1 : 1;
	return x->order < y->order ? -1 : (x->order > y->order ? 1 : 0);
}

/* The candidates again (a completer's), then the matches and selection. */
static void
refresh(
	LatticeMinibuffer *self
){
	g_autofree gchar *query = NULL;
	g_autofree gchar *folded_query = NULL;
	guint i;

	if (self->completer != NULL)
	{
		g_clear_pointer(&self->candidates, g_ptr_array_unref);
		self->candidates = self->completer(self->input->str, &query, self->completer_data);
	}
	else if (self->candidates == NULL && self->fixed != NULL)
		self->candidates = g_ptr_array_ref(self->fixed);
	if (query == NULL)
		query = g_strdup(self->input->str);
	g_strstrip(query);
	folded_query = g_utf8_casefold(query, -1);
	g_ptr_array_set_size(self->matches, 0);
	for (i = 0; self->candidates != NULL && i < self->candidates->len; i++)
	{
		LatticeCandidate *c = g_ptr_array_index(self->candidates, i);
		Match *m = g_new0(Match, 1);
		gint score = 0;

		m->candidate = c;
		m->label_pos = g_array_new(FALSE, FALSE, sizeof(guint));
		m->detail_pos = g_array_new(FALSE, FALSE, sizeof(guint));
		m->order = i;
		if (*query == '\0')
			m->group = 0;
		else if (lattice_fuzzy_match(query, c->label, &score, m->label_pos))
		{
			g_autofree gchar *folded = g_utf8_casefold(c->label, -1);

			m->score = score;
			m->group = strcmp(folded, folded_query) == 0 ? 0 : (g_str_has_prefix(folded, folded_query) ? 1 : 2);
		}
		else if (c->detail != NULL && lattice_fuzzy_match(query, c->detail, &score, m->detail_pos))
		{
			m->score = score / 2;
			m->group = 3;
		}
		else
		{
			match_free(m);
			continue;
		}
		g_ptr_array_add(self->matches, m);
	}
	if (*query != '\0')
		g_ptr_array_sort(self->matches, compare_matches);
	self->selected = self->matches->len > 0 ? 0 : -1;
	self->moved = FALSE;
	self->anchor = 0;
}

/* The candidate of match @index (which is in range). */
static LatticeCandidate *
match_candidate(
	LatticeMinibuffer *self,
	guint              index
){
	return ((Match *)g_ptr_array_index(self->matches, index))->candidate;
}

/* How many matches are list rows: all but the actions at the end. */
static guint
list_rows(
	LatticeMinibuffer *self
){
	guint n = self->matches->len;

	while (n > 0 && match_candidate(self, n - 1)->kind == LATTICE_CANDIDATE_ACTION)
		n--;
	return n;
}

/* Selects match @index and remembers which list row stays in view. */
static void
select_index(
	LatticeMinibuffer *self,
	gint               index
){
	self->selected = index;
	self->moved = TRUE;
	if (index >= 0 && (guint)index < list_rows(self))
		self->anchor = index;
}

/* Selects the candidate with @value; FALSE when none has it. */
static gboolean
select_value(
	LatticeMinibuffer *self,
	const gchar       *value
){
	guint i;

	for (i = 0; i < self->matches->len; i++)
		if (strcmp(match_candidate(self, i)->value, value) == 0)
		{
			select_index(self, (gint)i);
			return TRUE;
		}
	return FALSE;
}

/* ── prompts ─────────────────────────────────────────────────────────── */

/**
 * lattice_minibuffer_read:
 * @self: a #LatticeMinibuffer
 * @prompt: what is asked ("Find file or room:")
 * @initial: (nullable): the input to start with
 * @candidates: (nullable) (element-type LatticeCandidate) (transfer none):
 *   fixed candidates (copied)
 * @completer: (nullable) (scope notified) (closure completer_data): or
 *   candidates computed from the input
 * @completer_data: (nullable): for @completer
 * @completer_destroy: (nullable): frees @completer_data
 * @require_match: whether only a candidate answers (the input alone is
 *   "[No match]")
 * @done: (scope notified) (closure done_data): the answer, or %NULL
 *   when cancelled
 * @done_data: (nullable): for @done
 * @done_destroy: (nullable): frees @done_data
 *
 * Opens a prompt; a prompt already open is cancelled first.  @done runs
 * after the prompt closed, so it may open the next one.
 */
void
lattice_minibuffer_read(
	LatticeMinibuffer  *self,
	const gchar        *prompt,
	const gchar        *initial,
	GPtrArray          *candidates,
	LatticeCompleter    completer,
	gpointer            completer_data,
	GDestroyNotify      completer_destroy,
	gboolean            require_match,
	LatticePromptDone   done,
	gpointer            done_data,
	GDestroyNotify      done_destroy
){
	guint i;

	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	g_return_if_fail(prompt != NULL && done != NULL);
	if (self->open)
		lattice_minibuffer_cancel(self);
	self->open = TRUE;
	self->prompt = g_strdup(prompt);
	g_string_assign(self->input, initial != NULL ? initial : "");
	self->cursor = (guint)g_utf8_strlen(self->input->str, -1);
	if (candidates != NULL)
	{
		self->fixed = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
		for (i = 0; i < candidates->len; i++)
			g_ptr_array_add(self->fixed, lattice_candidate_copy(g_ptr_array_index(candidates, i)));
	}
	self->completer = completer;
	self->completer_data = completer_data;
	self->completer_destroy = completer_destroy;
	self->require_match = require_match;
	self->done = done;
	self->done_data = done_data;
	self->done_destroy = done_destroy;
	g_clear_pointer(&self->sequence, g_free);
	g_clear_pointer(&self->echo_hints, g_ptr_array_unref);
	refresh(self);
	changed(self);
}

/**
 * lattice_minibuffer_set_action:
 * @self: a #LatticeMinibuffer with an open prompt
 * @action: (nullable) (scope notified) (closure action_data)
 *   (destroy action_destroy): what choosing a %LATTICE_CANDIDATE_ACTION
 *   candidate does; %NULL for nothing
 * @action_data: (nullable): for @action
 * @action_destroy: (nullable): frees @action_data
 *
 * Lets an open prompt offer rows that act without closing it (fetching
 * older messages while searching): RET on one calls @action, and the
 * prompt stays open with the typed words.  Forgotten when the prompt
 * closes.
 */
void
lattice_minibuffer_set_action(
	LatticeMinibuffer   *self,
	LatticePromptAction  action,
	gpointer             action_data,
	GDestroyNotify       action_destroy
){
	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (!self->open)
	{
		if (action_destroy != NULL && action_data != NULL)
			action_destroy(action_data);
		return;
	}
	if (self->action_destroy != NULL && self->action_data != NULL)
		self->action_destroy(self->action_data);
	self->action = action;
	self->action_data = action_data;
	self->action_destroy = action_destroy;
}

/**
 * lattice_minibuffer_set_note:
 * @self: a #LatticeMinibuffer with an open prompt
 * @note: (nullable): plain text under the matches, or %NULL for none
 *
 * Says something about the open prompt's matches as a whole (how far
 * back a search reached).  It shows until the prompt closes or the note
 * is replaced.
 */
void
lattice_minibuffer_set_note(
	LatticeMinibuffer *self,
	const gchar       *note
){
	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (!self->open || g_strcmp0(note, self->note) == 0)
		return;
	g_free(self->note);
	self->note = g_strdup(note);
	changed(self);
}

/**
 * lattice_minibuffer_get_note:
 * @self: a #LatticeMinibuffer
 *
 * Returns: (nullable): the open prompt's note (plain text)
 */
const gchar *
lattice_minibuffer_get_note(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	return self->note;
}

/**
 * lattice_minibuffer_get_require_match:
 * @self: a #LatticeMinibuffer
 *
 * Whether the open prompt is answered from its list only.  A frontend
 * without a keyboard in sight (a phone) leaves the room to the list then,
 * and brings the keyboard up for the others.
 *
 * Returns: %TRUE when what is typed only narrows the list down; %FALSE
 *   when it can be the answer, and without a prompt
 */
gboolean
lattice_minibuffer_get_require_match(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), FALSE);
	return self->open && self->require_match;
}

/* Closes the prompt and answers: the callback runs last, so it may open
 * another prompt. */
static void
finish(
	LatticeMinibuffer *self,
	const gchar       *value
){
	g_autoptr(LatticeCandidate) chosen = NULL;
	g_autofree gchar *answer = g_strdup(value);
	LatticePromptDone done = self->done;
	gpointer data = self->done_data;
	GDestroyNotify destroy = self->done_destroy;

	if (value != NULL && self->selected >= 0 && (guint)self->selected < self->matches->len)
	{
		Match *m = g_ptr_array_index(self->matches, self->selected);

		if (g_strcmp0(m->candidate->value, value) == 0)
			chosen = lattice_candidate_copy(m->candidate);
	}
	self->done = NULL;
	self->done_data = NULL;
	self->done_destroy = NULL;
	clear_prompt(self);
	changed(self);
	if (done != NULL)
		done(answer, chosen, data);
	if (destroy != NULL && data != NULL)
		destroy(data);
}

/**
 * lattice_minibuffer_refresh:
 * @self: a #LatticeMinibuffer
 *
 * Asks an open prompt's completer for its candidates again, without a
 * change of input: for a completer whose answers arrive later (a search
 * running in the background).  A candidate the user moved to stays
 * selected while it is still there.  Does nothing without an open prompt.
 */
void
lattice_minibuffer_refresh(
	LatticeMinibuffer *self
){
	g_autofree gchar *selected = NULL;
	gint anchor;

	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (!self->open)
		return;
	if (self->moved && self->selected >= 0 && (guint)self->selected < self->matches->len)
		selected = g_strdup(match_candidate(self, (guint)self->selected)->value);
	anchor = self->anchor;
	refresh(self);
	if (selected != NULL && select_value(self, selected) && (guint)self->selected >= list_rows(self))
		self->anchor = anchor;
	changed(self);
}

/**
 * lattice_minibuffer_select:
 * @self: a #LatticeMinibuffer
 * @value: a candidate's value
 *
 * Moves the selection to the candidate with @value, as the arrow keys
 * would: it stays there while more candidates arrive, until something is
 * typed.
 *
 * Returns: whether there is such a candidate
 */
gboolean
lattice_minibuffer_select(
	LatticeMinibuffer *self,
	const gchar       *value
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), FALSE);
	g_return_val_if_fail(value != NULL, FALSE);
	if (!self->open || !select_value(self, value))
		return FALSE;
	changed(self);
	return TRUE;
}

/**
 * lattice_minibuffer_cancel:
 * @self: a #LatticeMinibuffer
 *
 * Closes an open prompt without an answer (its callback gets %NULL).
 */
void
lattice_minibuffer_cancel(
	LatticeMinibuffer *self
){
	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (self->open)
		finish(self, NULL);
}

/* ── editing ─────────────────────────────────────────────────────────── */

/* The byte offset of character @chars in the input. */
static gsize
byte_at(
	LatticeMinibuffer *self,
	guint              chars
){
	return (gsize)(g_utf8_offset_to_pointer(self->input->str, chars) - self->input->str);
}

static guint
input_chars(
	LatticeMinibuffer *self
){
	return (guint)g_utf8_strlen(self->input->str, -1);
}

/* Deletes characters [from, to) of the input; the cursor goes to @from. */
static void
delete_range(
	LatticeMinibuffer *self,
	guint              from,
	guint              to
){
	gsize a;
	gsize b;

	if (to <= from)
		return;
	a = byte_at(self, from);
	b = byte_at(self, to);
	g_string_erase(self->input, (gssize)a, (gssize)(b - a));
	self->cursor = from;
}

/**
 * lattice_minibuffer_insert:
 * @self: a #LatticeMinibuffer
 * @text: text to type at the cursor (a paste: newlines and controls
 *   become spaces)
 */
void
lattice_minibuffer_insert(
	LatticeMinibuffer *self,
	const gchar       *text
){
	GString *clean;
	const gchar *p;

	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (!self->open || text == NULL || !g_utf8_validate(text, -1, NULL))
		return;
	clean = g_string_new(NULL);
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(clean, g_unichar_iscntrl(c) ? ' ' : c);
	}
	if (input_chars(self) + (guint)g_utf8_strlen(clean->str, -1) <= MAX_INPUT_CHARS)
	{
		g_string_insert(self->input, (gssize)byte_at(self, self->cursor), clean->str);
		self->cursor += (guint)g_utf8_strlen(clean->str, -1);
		refresh(self);
		changed(self);
	}
	g_string_free(clean, TRUE);
}

/* Whether @c separates words (a path component counts as one). */
static gboolean
separator(
	gunichar c
){
	return c == '/' || c == ' ' || c == '-' || c == '_' || c == '.' || c == ':';
}

/* C-w: back over separators, then over the word. */
static void
delete_word(
	LatticeMinibuffer *self
){
	g_autofree gunichar *chars = g_utf8_to_ucs4_fast(self->input->str, -1, NULL);
	guint i = self->cursor;

	while (i > 0 && separator(chars[i - 1]))
		i--;
	while (i > 0 && !separator(chars[i - 1]))
		i--;
	delete_range(self, i, self->cursor);
}

/* The selected match, or NULL. */
static Match *
selected_match(
	LatticeMinibuffer *self
){
	if (self->selected < 0 || (guint)self->selected >= self->matches->len)
		return NULL;
	return g_ptr_array_index(self->matches, self->selected);
}

/* The input becomes @text, the cursor at its end. */
static void
set_input(
	LatticeMinibuffer *self,
	const gchar       *text
){
	g_string_assign(self->input, text);
	self->cursor = input_chars(self);
	refresh(self);
}

static void
move_selection(
	LatticeMinibuffer *self,
	gint               by
){
	gint n = (gint)self->matches->len;
	gboolean actions = list_rows(self) < self->matches->len;

	if (n == 0)
		return;
	/* actions sit under the list: one step up from the first row reaches
	 * them without walking through every match, and one step down leads
	 * back to the first row */
	if (actions && by == -1 && self->selected == 0)
		select_index(self, n - 1);
	else if (actions && by == 1 && self->selected == n - 1)
		select_index(self, 0);
	else
		select_index(self, CLAMP(self->selected + by, 0, n - 1));
}

/* RET: the selected candidate (a directory: descend; an action: do it,
 * the prompt stays open), else the input. */
static void
accept(
	LatticeMinibuffer *self
){
	Match *m = selected_match(self);

	if (m != NULL)
	{
		if (m->candidate->kind == LATTICE_CANDIDATE_DIRECTORY)
		{
			set_input(self, m->candidate->value);
			changed(self);
			return;
		}
		if (m->candidate->kind == LATTICE_CANDIDATE_ACTION)
		{
			/* a copy: the action may refresh the candidates */
			g_autoptr(LatticeCandidate) chosen = lattice_candidate_copy(m->candidate);

			self->moved = TRUE;
			if (self->action != NULL)
				self->action(chosen, self->action_data);
			return;
		}
		finish(self, m->candidate->value);
		return;
	}
	if (self->require_match)
	{
		lattice_minibuffer_message(self, "[No match]");
		return;
	}
	finish(self, self->input->str);
}

/**
 * lattice_minibuffer_choose:
 * @self: a #LatticeMinibuffer
 * @index: below lattice_minibuffer_get_n_matches()
 *
 * Chooses a match as RET on it would: a click on its row.
 */
void
lattice_minibuffer_choose(
	LatticeMinibuffer *self,
	guint              index
){
	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (!self->open || index >= self->matches->len)
		return;
	select_index(self, (gint)index);
	accept(self);
}

/**
 * lattice_minibuffer_handle_key:
 * @self: a #LatticeMinibuffer
 * @key: a key's canonical name (lattice_key_name())
 *
 * Handles a key while a prompt is open (see the top of this file).
 *
 * Returns: whether the key was the minibuffer's: every key is while a
 *   prompt is open, except C-y (the frontend pastes); none otherwise
 */
gboolean
lattice_minibuffer_handle_key(
	LatticeMinibuffer *self,
	const gchar       *key
){
	guint n;

	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), FALSE);
	if (!self->open || key == NULL)
		return FALSE;
	n = input_chars(self);
	if (strcmp(key, "C-y") == 0)
		return FALSE;
	if (strcmp(key, "C-g") == 0 || strcmp(key, "ESC") == 0)
	{
		lattice_minibuffer_message(self, "Quit");
		finish(self, NULL);
		return TRUE;
	}
	if (strcmp(key, "RET") == 0)
	{
		accept(self);
		return TRUE;
	}
	if (strcmp(key, "M-RET") == 0)
	{
		if (self->require_match)
			accept(self);
		else
			finish(self, self->input->str);
		return TRUE;
	}
	if (strcmp(key, "TAB") == 0)
	{
		Match *m = selected_match(self);

		/* an action has no text to complete to: the typed words stay */
		if (m != NULL && m->candidate->kind != LATTICE_CANDIDATE_ACTION)
			set_input(self, (m->candidate->kind == LATTICE_CANDIDATE_FILE ||
			                 m->candidate->kind == LATTICE_CANDIDATE_DIRECTORY) ? m->candidate->value
			                                                                    : m->candidate->label);
	}
	else if (strcmp(key, "C-j") == 0 || strcmp(key, "C-n") == 0 || strcmp(key, "Down") == 0)
		move_selection(self, 1);
	else if (strcmp(key, "C-k") == 0 || strcmp(key, "C-p") == 0 || strcmp(key, "Up") == 0)
		move_selection(self, -1);
	else if (strcmp(key, "Page_Down") == 0 || strcmp(key, "C-v") == 0)
		move_selection(self, PAGE_STEP);
	else if (strcmp(key, "Page_Up") == 0 || strcmp(key, "M-v") == 0)
		move_selection(self, -PAGE_STEP);
	else if (strcmp(key, "M-<") == 0)
		move_selection(self, -(gint)self->matches->len);
	else if (strcmp(key, "M->") == 0)
		move_selection(self, (gint)self->matches->len);
	else if (strcmp(key, "DEL") == 0)
	{
		if (self->cursor > 0)
			delete_range(self, self->cursor - 1, self->cursor);
		refresh(self);
	}
	else if (strcmp(key, "Delete") == 0 || strcmp(key, "C-d") == 0)
	{
		if (self->cursor < n)
			delete_range(self, self->cursor, self->cursor + 1);
		refresh(self);
	}
	else if (strcmp(key, "Left") == 0 || strcmp(key, "C-b") == 0)
		self->cursor = self->cursor > 0 ? self->cursor - 1 : 0;
	else if (strcmp(key, "Right") == 0 || strcmp(key, "C-f") == 0)
		self->cursor = MIN(self->cursor + 1, n);
	else if (strcmp(key, "Home") == 0 || strcmp(key, "C-a") == 0)
		self->cursor = 0;
	else if (strcmp(key, "End") == 0 || strcmp(key, "C-e") == 0)
		self->cursor = n;
	else if (strcmp(key, "C-K") == 0)
	{
		delete_range(self, self->cursor, n);
		refresh(self);
	}
	else if (strcmp(key, "C-u") == 0)
	{
		delete_range(self, 0, n);
		refresh(self);
	}
	else if (strcmp(key, "C-w") == 0 || strcmp(key, "M-DEL") == 0)
	{
		delete_word(self);
		refresh(self);
	}
	else if (strcmp(key, "SPC") == 0)
	{
		lattice_minibuffer_insert(self, " ");
		return TRUE;
	}
	else if (g_utf8_strlen(key, -1) == 1)
	{
		lattice_minibuffer_insert(self, key);
		return TRUE;
	}
	/* any other key (a chord the prompt has no use for) is swallowed */
	changed(self);
	return TRUE;
}

/* ── the echo area and messages ──────────────────────────────────────── */

/**
 * lattice_minibuffer_echo:
 * @self: a #LatticeMinibuffer
 * @sequence: (nullable): the half-typed keys ("C-x"); %NULL closes the
 *   echo area
 * @hints: (nullable) (element-type LatticeKeyHint) (transfer none): the
 *   keys that may follow (lattice_keymap_get_continuations())
 */
void
lattice_minibuffer_echo(
	LatticeMinibuffer *self,
	const gchar       *sequence,
	GPtrArray         *hints
){
	guint i;

	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	g_free(self->sequence);
	self->sequence = g_strdup(sequence);
	g_clear_pointer(&self->echo_hints, g_ptr_array_unref);
	if (sequence != NULL && hints != NULL)
	{
		self->echo_hints = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_key_hint_free);
		for (i = 0; i < hints->len; i++)
			g_ptr_array_add(self->echo_hints, lattice_key_hint_copy(g_ptr_array_index(hints, i)));
	}
	changed(self);
}

static gboolean
on_message_timeout(
	gpointer user_data
){
	LatticeMinibuffer *self = user_data;

	self->message_id = 0;
	g_clear_pointer(&self->message, g_free);
	changed(self);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_minibuffer_message:
 * @self: a #LatticeMinibuffer
 * @text: (nullable): what to say (plain text), for three seconds; %NULL
 *   clears the message
 *
 * "Quit" again while "Quit" still shows clears it instead: a second C-g
 * dismisses the message, as the user does not want to wait it out.
 */
void
lattice_minibuffer_message(
	LatticeMinibuffer *self,
	const gchar       *text
){
	g_return_if_fail(LATTICE_IS_MINIBUFFER(self));
	if (text != NULL && !self->open && g_strcmp0(text, "Quit") == 0 && g_strcmp0(self->message, "Quit") == 0)
		text = NULL;
	if (self->message_id != 0)
	{
		g_source_remove(self->message_id);
		self->message_id = 0;
	}
	g_free(self->message);
	self->message = g_strdup(text);
	if (text != NULL)
		self->message_id = g_timeout_add_seconds(MESSAGE_SECONDS, on_message_timeout, self);
	changed(self);
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * lattice_minibuffer_get_state:
 * @self: a #LatticeMinibuffer
 *
 * Returns: what to show: a prompt, else the echo area, else a message
 */
LatticeMinibufferState
lattice_minibuffer_get_state(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), LATTICE_MINIBUFFER_HIDDEN);
	if (self->open)
		return LATTICE_MINIBUFFER_PROMPT;
	if (self->sequence != NULL)
		return LATTICE_MINIBUFFER_ECHO;
	if (self->message != NULL)
		return LATTICE_MINIBUFFER_MESSAGE;
	return LATTICE_MINIBUFFER_HIDDEN;
}

/**
 * lattice_minibuffer_get_prompt:
 * @self: a #LatticeMinibuffer
 *
 * Returns: (nullable): the open prompt's question
 */
const gchar *
lattice_minibuffer_get_prompt(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	return self->prompt;
}

/**
 * lattice_minibuffer_get_input:
 * @self: a #LatticeMinibuffer
 *
 * Returns: what is typed
 */
const gchar *
lattice_minibuffer_get_input(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	return self->input->str;
}

/**
 * lattice_minibuffer_get_cursor:
 * @self: a #LatticeMinibuffer
 *
 * Returns: the cursor, in characters into the input
 */
guint
lattice_minibuffer_get_cursor(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), 0);
	return self->cursor;
}

/**
 * lattice_minibuffer_get_n_matches:
 * @self: a #LatticeMinibuffer
 *
 * Returns: how many candidates match the input
 */
guint
lattice_minibuffer_get_n_matches(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), 0);
	return self->matches->len;
}

/**
 * lattice_minibuffer_get_match:
 * @self: a #LatticeMinibuffer
 * @index: below lattice_minibuffer_get_n_matches()
 *
 * Returns: (transfer none) (nullable): the @index'th match, best first
 */
const LatticeCandidate *
lattice_minibuffer_get_match(
	LatticeMinibuffer *self,
	guint              index
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	if (index >= self->matches->len)
		return NULL;
	return ((Match *)g_ptr_array_index(self->matches, index))->candidate;
}

/**
 * lattice_minibuffer_get_match_positions:
 * @self: a #LatticeMinibuffer
 * @index: below lattice_minibuffer_get_n_matches()
 * @detail: the detail's positions instead of the label's
 *
 * Returns: (transfer none) (nullable) (element-type guint): the
 *   character offsets the input matched, ascending, to highlight
 */
GArray *
lattice_minibuffer_get_match_positions(
	LatticeMinibuffer *self,
	guint              index,
	gboolean           detail
){
	Match *m;

	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	if (index >= self->matches->len)
		return NULL;
	m = g_ptr_array_index(self->matches, index);
	return detail ? m->detail_pos : m->label_pos;
}

/**
 * lattice_minibuffer_get_selected:
 * @self: a #LatticeMinibuffer
 *
 * Returns: the selected match, or -1
 */
gint
lattice_minibuffer_get_selected(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), -1);
	return self->selected;
}

/**
 * lattice_minibuffer_get_n_actions:
 * @self: a #LatticeMinibuffer
 *
 * How many of the matches, at their end, are actions
 * (%LATTICE_CANDIDATE_ACTION).  A frontend draws those under the list and
 * the note, whatever part of the list is in view.
 *
 * Returns: the number of actions
 */
guint
lattice_minibuffer_get_n_actions(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), 0);
	return self->matches->len - list_rows(self);
}

/**
 * lattice_minibuffer_get_first_visible:
 * @self: a #LatticeMinibuffer
 * @rows: how many matches the frontend shows at once (its actions not
 *   counted: lattice_minibuffer_get_n_actions())
 *
 * Returns: the first match to show so the selection is in view, near
 *   the middle when it can be
 */
guint
lattice_minibuffer_get_first_visible(
	LatticeMinibuffer *self,
	guint              rows
){
	gint first;
	gint n;

	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), 0);
	n = (gint)list_rows(self);
	if (self->selected < 0 || rows == 0 || n <= (gint)rows)
		return 0;
	/* on an action the list stays where it was */
	first = (self->selected < n ? self->selected : self->anchor) - (gint)rows / 2;
	return (guint)CLAMP(first, 0, n - (gint)rows);
}

/**
 * lattice_minibuffer_get_sequence:
 * @self: a #LatticeMinibuffer
 *
 * Returns: (nullable): the half-typed keys the echo area shows
 */
const gchar *
lattice_minibuffer_get_sequence(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	return self->sequence;
}

/**
 * lattice_minibuffer_get_hints:
 * @self: a #LatticeMinibuffer
 *
 * The hint line: the prompt's keys, or the keys that may follow a
 * half-typed sequence.
 *
 * Returns: (transfer none) (nullable) (element-type LatticeKeyHint): the
 *   hints, or %NULL
 */
GPtrArray *
lattice_minibuffer_get_hints(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	if (self->open)
		return self->prompt_hints;
	return self->echo_hints;
}

/**
 * lattice_minibuffer_get_message:
 * @self: a #LatticeMinibuffer
 *
 * Returns: (nullable): the message shown, or %NULL
 */
const gchar *
lattice_minibuffer_get_message(
	LatticeMinibuffer *self
){
	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(self), NULL);
	return self->message;
}

/* ── file names ──────────────────────────────────────────────────────── */

static gint
compare_files(
	gconstpointer a,
	gconstpointer b
){
	const LatticeCandidate *x = *(const LatticeCandidate * const *)a;
	const LatticeCandidate *y = *(const LatticeCandidate * const *)b;

	if ((x->kind == LATTICE_CANDIDATE_DIRECTORY) != (y->kind == LATTICE_CANDIDATE_DIRECTORY))
		return x->kind == LATTICE_CANDIDATE_DIRECTORY ? -1 : 1;
	return g_utf8_collate(x->label, y->label);
}

/**
 * lattice_minibuffer_complete_files:
 * @input: what is typed: a path ("~/Doc", "/etc/", "./src/m")
 * @query: (out) (transfer full) (nullable): the part to match: after the
 *   last '/'
 *
 * A file prompt's completer: the entries of the directory @input names
 * up to its last '/' (~ is the home directory), directories first, each
 * valued in the user's own spelling ("~/Documents/").  Hidden entries
 * only once the part after the '/' starts with '.'.  At most 5000.
 * Reads the directory on the caller's thread: a frontend's prompt uses
 * lattice_minibuffer_complete_files_async() instead.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the entries
 */
GPtrArray *
lattice_minibuffer_complete_files(
	const gchar  *input,
	gchar       **query
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autofree gchar *typed_dir = NULL;
	g_autofree gchar *real_dir = NULL;
	g_autoptr(GDir) dir = NULL;
	const gchar *slash;
	const gchar *tail;
	const gchar *name;
	gboolean hidden;

	if (query != NULL)
		*query = NULL;
	if (input == NULL)
		input = "";
	if (strcmp(input, "~") == 0)
		input = "~/";
	slash = strrchr(input, '/');
	if (slash == NULL)
	{
		typed_dir = g_strdup("");
		tail = input;
	}
	else
	{
		typed_dir = g_strndup(input, (gsize)(slash - input + 1));
		tail = slash + 1;
	}
	if (query != NULL)
		*query = g_strdup(tail);
	if (slash == NULL)
		real_dir = g_get_current_dir();
	else if (g_str_has_prefix(input, "~/"))
		real_dir = g_build_filename(g_get_home_dir(), typed_dir + 2, NULL);
	else
		real_dir = g_strdup(typed_dir);
	dir = g_dir_open(real_dir, 0, NULL);
	if (dir == NULL)
		return out;
	hidden = tail[0] == '.';
	while ((name = g_dir_read_name(dir)) != NULL && out->len < MAX_FILES)
	{
		g_autofree gchar *full = NULL;
		g_autofree gchar *label = NULL;
		g_autofree gchar *value = NULL;
		gboolean is_dir;

		if ((name[0] == '.') != hidden || !g_utf8_validate(name, -1, NULL))
			continue;
		full = g_build_filename(real_dir, name, NULL);
		is_dir = g_file_test(full, G_FILE_TEST_IS_DIR);
		label = is_dir ? g_strconcat(name, "/", NULL) : g_strdup(name);
		value = g_strconcat(typed_dir, label, NULL);
		g_ptr_array_add(out, lattice_candidate_new(is_dir ? LATTICE_CANDIDATE_DIRECTORY : LATTICE_CANDIDATE_FILE,
		                                           label, NULL, value));
	}
	g_ptr_array_sort(out, compare_files);
	return out;
}

/* ── file completion off the main loop ──────────────────────────────── */

/* one directory entry, as the worker found it */
typedef struct
{
	gchar    *name;
	gboolean  is_dir;
} FileEntry;

static void
file_entry_free(
	gpointer data
){
	FileEntry *entry = data;

	g_free(entry->name);
	g_free(entry);
}

/*
 * FileCompletion:
 * A file prompt's state: the last directory listed (on a worker thread)
 * and its entries.  The completer answers from it and, for a directory it
 * has not listed yet, starts the listing and answers nothing; the
 * listing refreshes the prompt when it is in.
 */
typedef struct
{
	GWeakRef   minibuffer;
	gchar     *dir;       /* the directory listed, or NULL */
	GPtrArray *entries;   /* FileEntry */
	gchar     *loading;   /* the directory being listed, or NULL */
	gint       ref;
} FileCompletion;

static void
file_completion_unref(
	FileCompletion *fc
){
	if (--fc->ref > 0)
		return;
	g_weak_ref_clear(&fc->minibuffer);
	g_free(fc->dir);
	g_clear_pointer(&fc->entries, g_ptr_array_unref);
	g_free(fc->loading);
	g_free(fc);
}

/**
 * lattice_minibuffer_file_completion_new: (skip)
 * @self: the minibuffer the prompt is on
 *
 * The data for lattice_minibuffer_complete_files_async(); free it with
 * lattice_minibuffer_file_completion_free() (the prompt's
 * completer_destroy).
 *
 * Returns: (transfer full): the state
 */
gpointer
lattice_minibuffer_file_completion_new(
	LatticeMinibuffer *self
){
	FileCompletion *fc;

	fc = g_new0(FileCompletion, 1);
	g_weak_ref_init(&fc->minibuffer, self);
	fc->ref = 1;
	return fc;
}

/**
 * lattice_minibuffer_file_completion_free: (skip)
 * @data: from lattice_minibuffer_file_completion_new()
 */
void
lattice_minibuffer_file_completion_free(
	gpointer data
){
	file_completion_unref(data);
}

static void
list_dir_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autoptr(GDir) dir = NULL;
	GPtrArray *entries;
	const gchar *name;

	(void)source;
	(void)cancellable;
	entries = g_ptr_array_new_with_free_func(file_entry_free);
	dir = g_dir_open(data, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL && entries->len < MAX_FILES * 2)
	{
		g_autofree gchar *full = NULL;
		FileEntry *entry;

		if (!g_utf8_validate(name, -1, NULL))
			continue;
		full = g_build_filename(data, name, NULL);
		entry = g_new0(FileEntry, 1);
		entry->name = g_strdup(name);
		entry->is_dir = g_file_test(full, G_FILE_TEST_IS_DIR);
		g_ptr_array_add(entries, entry);
	}
	g_task_return_pointer(task, entries, (GDestroyNotify)g_ptr_array_unref);
}

static void
on_dir_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FileCompletion *fc = user_data;
	g_autoptr(LatticeMinibuffer) minibuffer = NULL;
	GPtrArray *entries;
	const gchar *dir = g_task_get_task_data(G_TASK(result));

	(void)source;
	entries = g_task_propagate_pointer(G_TASK(result), NULL);
	if (g_strcmp0(fc->loading, dir) == 0)
	{
		g_free(fc->dir);
		fc->dir = g_strdup(dir);
		g_clear_pointer(&fc->entries, g_ptr_array_unref);
		fc->entries = g_steal_pointer(&entries);
		g_clear_pointer(&fc->loading, g_free);
		/* the prompt asks its completer again, which answers from this */
		minibuffer = g_weak_ref_get(&fc->minibuffer);
		if (minibuffer != NULL)
			lattice_minibuffer_refresh(minibuffer);
	}
	if (entries != NULL)
		g_ptr_array_unref(entries);
	file_completion_unref(fc);
}

/**
 * lattice_minibuffer_complete_files_async: (skip)
 * @input: what is typed: a path ("~/Doc", "/etc/", "./src/m")
 * @query: (out) (transfer full) (nullable): the part to match: after the
 *   last '/'
 * @user_data: from lattice_minibuffer_file_completion_new()
 *
 * lattice_minibuffer_complete_files() for a frontend: the directory is
 * listed on a worker thread and the prompt refreshed when it is in;
 * until then (and for a directory being listed) there are no candidates.
 * A #LatticeCompleter.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the entries
 */
GPtrArray *
lattice_minibuffer_complete_files_async(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	FileCompletion *fc = user_data;
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autofree gchar *typed_dir = NULL;
	g_autofree gchar *real_dir = NULL;
	const gchar *slash;
	const gchar *tail;
	gboolean hidden;
	guint i;

	if (query != NULL)
		*query = NULL;
	if (input == NULL)
		input = "";
	if (strcmp(input, "~") == 0)
		input = "~/";
	slash = strrchr(input, '/');
	if (slash == NULL)
	{
		typed_dir = g_strdup("");
		tail = input;
	}
	else
	{
		typed_dir = g_strndup(input, (gsize)(slash - input + 1));
		tail = slash + 1;
	}
	if (query != NULL)
		*query = g_strdup(tail);
	if (slash == NULL)
		real_dir = g_get_current_dir();
	else if (g_str_has_prefix(input, "~/"))
		real_dir = g_build_filename(g_get_home_dir(), typed_dir + 2, NULL);
	else
		real_dir = g_strdup(typed_dir);

	if (g_strcmp0(fc->dir, real_dir) != 0)
	{
		/* not listed yet: list it off the main loop, answer later */
		if (g_strcmp0(fc->loading, real_dir) != 0)
		{
			g_autoptr(GTask) task = NULL;

			g_free(fc->loading);
			fc->loading = g_strdup(real_dir);
			fc->ref++;
			task = g_task_new(NULL, NULL, on_dir_listed, fc);
			g_task_set_task_data(task, g_strdup(real_dir), g_free);
			g_task_run_in_thread(task, list_dir_thread);
		}
		return out;
	}
	hidden = tail[0] == '.';
	for (i = 0; fc->entries != NULL && i < fc->entries->len && out->len < MAX_FILES; i++)
	{
		FileEntry *entry = g_ptr_array_index(fc->entries, i);
		g_autofree gchar *label = NULL;
		g_autofree gchar *value = NULL;

		if ((entry->name[0] == '.') != hidden)
			continue;
		label = entry->is_dir ? g_strconcat(entry->name, "/", NULL) : g_strdup(entry->name);
		value = g_strconcat(typed_dir, label, NULL);
		g_ptr_array_add(out, lattice_candidate_new(entry->is_dir ? LATTICE_CANDIDATE_DIRECTORY
		                                                         : LATTICE_CANDIDATE_FILE,
		                                           label, NULL, value));
	}
	g_ptr_array_sort(out, compare_files);
	return out;
}
