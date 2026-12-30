/* lattice-keymap.h - key sequences, profiles, which-key
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_KEYMAP_H
#define LATTICE_KEYMAP_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeKeymapProfile:
 * @LATTICE_KEYMAP_PROFILE_DOOM: Doom Emacs: vim navigation out of the
 *   composer, Emacs chords (C-x, C-c, M-x) everywhere, a SPC leader
 * @LATTICE_KEYMAP_PROFILE_EMACS: GNU Emacs: the chords, no modes
 * @LATTICE_KEYMAP_PROFILE_VIM: vim navigation only, no chords
 * @LATTICE_KEYMAP_PROFILE_NONE: no editor style: no modes and no chord
 *   prefixes, only a desktop application's usual shortcuts (Ctrl+F,
 *   Ctrl+Shift+P, F1, ...); the default
 *
 * A complete style of keys (`ui.keymap`).  Append-only.
 */
typedef enum
{
	LATTICE_KEYMAP_PROFILE_DOOM,
	LATTICE_KEYMAP_PROFILE_EMACS,
	LATTICE_KEYMAP_PROFILE_VIM,
	LATTICE_KEYMAP_PROFILE_NONE
} LatticeKeymapProfile;

GType
lattice_keymap_profile_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEYMAP_PROFILE (lattice_keymap_profile_get_type())

/**
 * LatticeKeymapState:
 * @LATTICE_KEYMAP_STATE_GLOBAL: always, also while typing in the composer
 * @LATTICE_KEYMAP_STATE_NORMAL: only when not typing (doom and vim's
 *   normal mode: the composer does not have the keyboard)
 *
 * When a binding's keys work.
 */
typedef enum
{
	LATTICE_KEYMAP_STATE_GLOBAL,
	LATTICE_KEYMAP_STATE_NORMAL
} LatticeKeymapState;

GType
lattice_keymap_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEYMAP_STATE (lattice_keymap_state_get_type())

/**
 * LatticeKeyResult:
 * @LATTICE_KEY_RESULT_PASS: not the keymap's: the frontend handles the key
 * @LATTICE_KEY_RESULT_PENDING: the key started or continued a sequence;
 *   wait for the next (lattice_keymap_get_pending(), the which-key list)
 * @LATTICE_KEY_RESULT_COMMAND: a sequence completed: run its command
 * @LATTICE_KEY_RESULT_UNDEFINED: a half-typed sequence ended with a key
 *   that continues nothing ("C-x C-z is undefined"); nothing runs
 * @LATTICE_KEY_RESULT_QUIT: C-g cancelled a half-typed sequence
 *
 * What lattice_keymap_feed() made of a key.
 */
typedef enum
{
	LATTICE_KEY_RESULT_PASS,
	LATTICE_KEY_RESULT_PENDING,
	LATTICE_KEY_RESULT_COMMAND,
	LATTICE_KEY_RESULT_UNDEFINED,
	LATTICE_KEY_RESULT_QUIT
} LatticeKeyResult;

GType
lattice_key_result_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEY_RESULT (lattice_key_result_get_type())

/**
 * LatticePickerAction:
 * @LATTICE_PICKER_PASS: not the picker's: the frontend handles the key
 *   (it types, while the search has the keyboard)
 * @LATTICE_PICKER_PENDING: taken; the next key completes it (g of g g)
 * @LATTICE_PICKER_LEFT: the item before
 * @LATTICE_PICKER_RIGHT: the item after
 * @LATTICE_PICKER_UP: a row up
 * @LATTICE_PICKER_DOWN: a row down
 * @LATTICE_PICKER_HALF_PAGE_UP: half a page up
 * @LATTICE_PICKER_HALF_PAGE_DOWN: half a page down
 * @LATTICE_PICKER_PAGE_UP: a page up
 * @LATTICE_PICKER_PAGE_DOWN: a page down
 * @LATTICE_PICKER_FIRST: the first item
 * @LATTICE_PICKER_LAST: the last item
 * @LATTICE_PICKER_CHOOSE: take the selected item
 * @LATTICE_PICKER_SEARCH: the search gets the keyboard
 * @LATTICE_PICKER_BROWSE: the search gives it back, its text kept
 * @LATTICE_PICKER_CLOSE: close the picker, nothing chosen
 *
 * What a key does in a picker (the sticker grid):
 * lattice_keymap_feed_picker().  Append-only.  Since 0.51.6.
 */
typedef enum
{
	LATTICE_PICKER_PASS,
	LATTICE_PICKER_PENDING,
	LATTICE_PICKER_LEFT,
	LATTICE_PICKER_RIGHT,
	LATTICE_PICKER_UP,
	LATTICE_PICKER_DOWN,
	LATTICE_PICKER_HALF_PAGE_UP,
	LATTICE_PICKER_HALF_PAGE_DOWN,
	LATTICE_PICKER_PAGE_UP,
	LATTICE_PICKER_PAGE_DOWN,
	LATTICE_PICKER_FIRST,
	LATTICE_PICKER_LAST,
	LATTICE_PICKER_CHOOSE,
	LATTICE_PICKER_SEARCH,
	LATTICE_PICKER_BROWSE,
	LATTICE_PICKER_CLOSE
} LatticePickerAction;

GType
lattice_picker_action_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_PICKER_ACTION (lattice_picker_action_get_type())

/**
 * LatticeKeyHint:
 *
 * One key that may follow a half-typed sequence (the which-key list),
 * or one binding (lattice_keymap_list_bindings()).
 */
typedef struct _LatticeKeyHint LatticeKeyHint;

GType
lattice_key_hint_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEY_HINT (lattice_key_hint_get_type())

LatticeKeyHint *
lattice_key_hint_new(
	const gchar *key,
	const gchar *description,
	gboolean     is_prefix
);

LatticeKeyHint *
lattice_key_hint_copy(
	const LatticeKeyHint *self
);

void
lattice_key_hint_free(
	LatticeKeyHint *self
);

const gchar *
lattice_key_hint_get_key(
	const LatticeKeyHint *self
);

const gchar *
lattice_key_hint_get_description(
	const LatticeKeyHint *self
);

gboolean
lattice_key_hint_get_is_prefix(
	const LatticeKeyHint *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeKeyHint, lattice_key_hint_free)

#define LATTICE_TYPE_KEYMAP (lattice_keymap_get_type())
G_DECLARE_FINAL_TYPE(LatticeKeymap, lattice_keymap, LATTICE, KEYMAP, GObject)

LatticeKeymap *
lattice_keymap_new(
	LatticeKeymapProfile profile
);

LatticeKeymapProfile
lattice_keymap_profile_from_string(
	const gchar *value
);

gboolean
lattice_keymap_profile_is_modal(
	LatticeKeymapProfile profile
);

gboolean
lattice_keymap_is_modal(
	LatticeKeymap *self
);

LatticeKeymapProfile
lattice_keymap_get_profile(
	LatticeKeymap *self
);

void
lattice_keymap_set_profile(
	LatticeKeymap        *self,
	LatticeKeymapProfile  profile
);

gboolean
lattice_keymap_bind(
	LatticeKeymap       *self,
	LatticeKeymapState   state,
	const gchar         *sequence,
	const gchar         *command,
	GError             **error
);

void
lattice_keymap_bind_messages(
	LatticeKeymap *self
);

gboolean
lattice_keymap_bind_from_string(
	LatticeKeymap  *self,
	const gchar    *line,
	GError        **error
);

void
lattice_keymap_set_prefix_label(
	LatticeKeymap *self,
	const gchar   *prefix,
	const gchar   *label
);

const gchar *
lattice_keymap_lookup(
	LatticeKeymap      *self,
	LatticeKeymapState  state,
	const gchar        *sequence
);

LatticeKeyResult
lattice_keymap_feed(
	LatticeKeymap  *self,
	const gchar    *key,
	gboolean        typing,
	gchar         **command
);

const gchar *
lattice_keymap_get_pending(
	LatticeKeymap *self
);

void
lattice_keymap_reset(
	LatticeKeymap *self
);

GPtrArray *
lattice_keymap_get_continuations(
	LatticeKeymap *self,
	gboolean       typing
);

LatticePickerAction
lattice_keymap_feed_picker(
	LatticeKeymap *self,
	const gchar   *key,
	gboolean       typing
);

GPtrArray *
lattice_keymap_get_picker_hints(
	LatticeKeymap *self,
	gboolean       typing
);

GPtrArray *
lattice_keymap_list_bindings(
	LatticeKeymap *self
);

gchar *
lattice_key_sequence_describe(
	const gchar *sequence
);

gchar *
lattice_keymap_where_is(
	LatticeKeymap *self,
	const gchar   *command
);

G_END_DECLS

#endif /* LATTICE_KEYMAP_H */
