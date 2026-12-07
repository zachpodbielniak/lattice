/* lattice-emoji-private.h - the generated emoji table (library only)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EMOJI_PRIVATE_H
#define LATTICE_EMOJI_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-emoji-private.h is internal to liblattice."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* One fully-qualified emoji: glyph, CLDR short name, and shortcodes
 * separated by single spaces (the CLDR-derived code first). */
typedef struct
{
	const gchar *glyph;
	const gchar *name;
	const gchar *codes;
} LatticeEmojiRow;

extern const LatticeEmojiRow lattice_emoji_rows[];
extern const guint lattice_emoji_n_rows;

G_END_DECLS

#endif /* LATTICE_EMOJI_PRIVATE_H */
