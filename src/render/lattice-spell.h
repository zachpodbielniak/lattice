/* lattice-spell.h - spell checking for composers that draw their own text
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SPELL_H
#define LATTICE_SPELL_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_SPELL_MAX_SUGGESTIONS:
 *
 * The most suggestions lattice_spell_checker_suggest() returns.
 */
#define LATTICE_SPELL_MAX_SUGGESTIONS (8)

/**
 * LATTICE_SPELL_MAX_WORD:
 *
 * Words longer than this (in bytes) are never checked (nor flagged).
 */
#define LATTICE_SPELL_MAX_WORD (64)

#define LATTICE_TYPE_SPELL_CHECKER (lattice_spell_checker_get_type ())

G_DECLARE_FINAL_TYPE(LatticeSpellChecker, lattice_spell_checker, LATTICE, SPELL_CHECKER, GObject)

gboolean
lattice_spell_is_supported(void);

gchar **
lattice_spell_list_languages(void);

LatticeSpellChecker *
lattice_spell_checker_new(
	const gchar  *language,
	GError      **error
);

void
lattice_spell_checker_new_async(
	const gchar         *language,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeSpellChecker *
lattice_spell_checker_new_finish(
	GAsyncResult  *result,
	GError       **error
);

const gchar *
lattice_spell_checker_get_language(
	LatticeSpellChecker *self
);

gboolean
lattice_spell_checker_check_word(
	LatticeSpellChecker *self,
	const gchar         *word
);

gboolean
lattice_spell_checker_next_misspelled(
	LatticeSpellChecker *self,
	const gchar         *text,
	gsize                from,
	gsize               *start,
	gsize               *end
);

gchar **
lattice_spell_checker_suggest(
	LatticeSpellChecker *self,
	const gchar         *word
);

void
lattice_spell_checker_ignore_word(
	LatticeSpellChecker *self,
	const gchar         *word
);

G_END_DECLS

#endif /* LATTICE_SPELL_H */
