/* lattice-minibuffer.h - the minibuffer: prompts, completion, echo area
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MINIBUFFER_H
#define LATTICE_MINIBUFFER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeCandidateKind:
 * @LATTICE_CANDIDATE_PLAIN: a choice
 * @LATTICE_CANDIDATE_ROOM: a room (value: its id)
 * @LATTICE_CANDIDATE_FILE: a file (value: its path)
 * @LATTICE_CANDIDATE_DIRECTORY: a directory (value: its path with a
 *   trailing '/'): RET and TAB descend into it
 * @LATTICE_CANDIDATE_COMMAND: a command (value: its name)
 * @LATTICE_CANDIDATE_MESSAGE: a message found by search (value: its room
 *   id, event id and time in milliseconds, one per line); RET jumps to it
 * @LATTICE_CANDIDATE_ACTION: something to do while the prompt stays open
 *   (value: which; lattice_minibuffer_set_action()).  Actions come last
 *   in the candidates and are drawn under the others, always in view
 * @LATTICE_CANDIDATE_STICKER: a sticker, with its image
 *   (lattice_candidate_get_image()).  Since 0.51.6
 *
 * What a candidate stands for, for its icon or colour.
 */
typedef enum
{
	LATTICE_CANDIDATE_PLAIN,
	LATTICE_CANDIDATE_ROOM,
	LATTICE_CANDIDATE_FILE,
	LATTICE_CANDIDATE_DIRECTORY,
	LATTICE_CANDIDATE_COMMAND,
	LATTICE_CANDIDATE_MESSAGE,
	LATTICE_CANDIDATE_ACTION,
	LATTICE_CANDIDATE_STICKER
} LatticeCandidateKind;

GType
lattice_candidate_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CANDIDATE_KIND (lattice_candidate_kind_get_type())

/**
 * LatticeCandidate:
 *
 * One choice in a prompt: a label, a dimmed detail, the value it answers
 * with, its kind.
 */
typedef struct _LatticeCandidate LatticeCandidate;

GType
lattice_candidate_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CANDIDATE (lattice_candidate_get_type())

LatticeCandidate *
lattice_candidate_new(
	LatticeCandidateKind  kind,
	const gchar          *label,
	const gchar          *detail,
	const gchar          *value
);

LatticeCandidate *
lattice_candidate_copy(
	const LatticeCandidate *self
);

void
lattice_candidate_free(
	LatticeCandidate *self
);

LatticeCandidateKind
lattice_candidate_get_kind(
	const LatticeCandidate *self
);

const gchar *
lattice_candidate_get_label(
	const LatticeCandidate *self
);

const gchar *
lattice_candidate_get_detail(
	const LatticeCandidate *self
);

const gchar *
lattice_candidate_get_value(
	const LatticeCandidate *self
);

void
lattice_candidate_set_image(
	LatticeCandidate *self,
	const gchar      *image
);

const gchar *
lattice_candidate_get_image(
	const LatticeCandidate *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeCandidate, lattice_candidate_free)

/**
 * LatticeMinibufferState:
 * @LATTICE_MINIBUFFER_HIDDEN: nothing to show
 * @LATTICE_MINIBUFFER_ECHO: a key sequence is half typed (the which-key list)
 * @LATTICE_MINIBUFFER_MESSAGE: a message, for a few seconds
 * @LATTICE_MINIBUFFER_PROMPT: a prompt reads an answer
 *
 * What the minibuffer shows.
 */
typedef enum
{
	LATTICE_MINIBUFFER_HIDDEN,
	LATTICE_MINIBUFFER_ECHO,
	LATTICE_MINIBUFFER_MESSAGE,
	LATTICE_MINIBUFFER_PROMPT
} LatticeMinibufferState;

GType
lattice_minibuffer_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_MINIBUFFER_STATE (lattice_minibuffer_state_get_type())

/**
 * LatticeCompleter:
 * @input: what is typed
 * @query: (out) (transfer full) (nullable): what to match the candidates
 *   against (a file prompt: the part after the last '/'); %NULL: @input
 * @user_data: the completer's data
 *
 * Computes a prompt's candidates from its input.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the
 *   candidates, in the order they show before anything matches
 */
typedef GPtrArray *(*LatticeCompleter)(const gchar  *input,
                                       gchar       **query,
                                       gpointer      user_data);

/**
 * LatticePromptDone:
 * @value: (nullable): the answer (a candidate's value, or the input), or
 *   %NULL when the prompt was cancelled
 * @candidate: (nullable): the candidate chosen, or %NULL
 * @user_data: the prompt's data
 *
 * A prompt finished.
 */
typedef void (*LatticePromptDone)(const gchar            *value,
                                  const LatticeCandidate *candidate,
                                  gpointer                user_data);

/**
 * LatticePromptAction:
 * @candidate: the %LATTICE_CANDIDATE_ACTION candidate chosen
 * @user_data: the prompt's data
 *
 * An action was chosen in an open prompt, which stays open with what was
 * typed.
 */
typedef void (*LatticePromptAction)(const LatticeCandidate *candidate,
                                    gpointer                user_data);

#define LATTICE_TYPE_MINIBUFFER (lattice_minibuffer_get_type())
G_DECLARE_FINAL_TYPE(LatticeMinibuffer, lattice_minibuffer, LATTICE, MINIBUFFER, GObject)

LatticeMinibuffer *
lattice_minibuffer_new(void);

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
);

void
lattice_minibuffer_set_action(
	LatticeMinibuffer   *self,
	LatticePromptAction  action,
	gpointer             action_data,
	GDestroyNotify       action_destroy
);

void
lattice_minibuffer_set_note(
	LatticeMinibuffer *self,
	const gchar       *note
);

const gchar *
lattice_minibuffer_get_note(
	LatticeMinibuffer *self
);

gboolean
lattice_minibuffer_get_require_match(
	LatticeMinibuffer *self
);

void
lattice_minibuffer_refresh(
	LatticeMinibuffer *self
);

gboolean
lattice_minibuffer_select(
	LatticeMinibuffer *self,
	const gchar       *value
);

void
lattice_minibuffer_choose(
	LatticeMinibuffer *self,
	guint              index
);

void
lattice_minibuffer_cancel(
	LatticeMinibuffer *self
);

gboolean
lattice_minibuffer_handle_key(
	LatticeMinibuffer *self,
	const gchar       *key
);

void
lattice_minibuffer_insert(
	LatticeMinibuffer *self,
	const gchar       *text
);

void
lattice_minibuffer_echo(
	LatticeMinibuffer *self,
	const gchar       *sequence,
	GPtrArray         *hints
);

void
lattice_minibuffer_message(
	LatticeMinibuffer *self,
	const gchar       *text
);

LatticeMinibufferState
lattice_minibuffer_get_state(
	LatticeMinibuffer *self
);

const gchar *
lattice_minibuffer_get_prompt(
	LatticeMinibuffer *self
);

const gchar *
lattice_minibuffer_get_input(
	LatticeMinibuffer *self
);

guint
lattice_minibuffer_get_cursor(
	LatticeMinibuffer *self
);

guint
lattice_minibuffer_get_n_matches(
	LatticeMinibuffer *self
);

const LatticeCandidate *
lattice_minibuffer_get_match(
	LatticeMinibuffer *self,
	guint              index
);

GArray *
lattice_minibuffer_get_match_positions(
	LatticeMinibuffer *self,
	guint              index,
	gboolean           detail
);

gint
lattice_minibuffer_get_selected(
	LatticeMinibuffer *self
);

guint
lattice_minibuffer_get_n_actions(
	LatticeMinibuffer *self
);

guint
lattice_minibuffer_get_first_visible(
	LatticeMinibuffer *self,
	guint              rows
);

const gchar *
lattice_minibuffer_get_sequence(
	LatticeMinibuffer *self
);

GPtrArray *
lattice_minibuffer_get_hints(
	LatticeMinibuffer *self
);

const gchar *
lattice_minibuffer_get_message(
	LatticeMinibuffer *self
);

GPtrArray *
lattice_minibuffer_complete_files(
	const gchar  *input,
	gchar       **query
);

gpointer
lattice_minibuffer_file_completion_new(
	LatticeMinibuffer *self
);

void
lattice_minibuffer_file_completion_free(
	gpointer data
);

GPtrArray *
lattice_minibuffer_complete_files_async(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
);

G_END_DECLS

#endif /* LATTICE_MINIBUFFER_H */
