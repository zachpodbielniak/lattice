/* lattice-key.h - key names as Emacs prints them, fuzzy matching
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_KEY_H
#define LATTICE_KEY_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeKeyModifiers:
 * @LATTICE_KEY_NONE: no modifier
 * @LATTICE_KEY_CTRL: Control (`C-`)
 * @LATTICE_KEY_ALT: Alt / Meta (`M-`)
 * @LATTICE_KEY_SHIFT: Shift (`S-`; only on named keys: a character
 *   carries Shift in itself, `G`, `:`)
 * @LATTICE_KEY_SUPER: Super (`s-`)
 *
 * The modifiers a frontend saw with a key.
 */
typedef enum /*< flags >*/
{
	LATTICE_KEY_NONE  = 0,
	LATTICE_KEY_CTRL  = 1 << 0,
	LATTICE_KEY_ALT   = 1 << 1,
	LATTICE_KEY_SHIFT = 1 << 2,
	LATTICE_KEY_SUPER = 1 << 3
} LatticeKeyModifiers;

GType
lattice_key_modifiers_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_KEY_MODIFIERS (lattice_key_modifiers_get_type())

gchar *
lattice_key_name(
	gunichar             character,
	const gchar         *named,
	LatticeKeyModifiers  modifiers
);

gboolean
lattice_key_sequence_is_valid(
	const gchar *sequence
);

gboolean
lattice_fuzzy_match(
	const gchar *query,
	const gchar *text,
	gint        *score,
	GArray      *positions
);

G_END_DECLS

#endif /* LATTICE_KEY_H */
