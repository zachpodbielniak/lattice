/* lattice-code-highlight-private.h - syntax highlighting for code blocks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CODE_HIGHLIGHT_PRIVATE_H
#define LATTICE_CODE_HIGHLIGHT_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-code-highlight-private.h is internal to liblattice."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* The most code one block is highlighted for (the rest stays plain). */
#define LATTICE_CODE_HIGHLIGHT_MAX_BYTES (64 * 1024)

/* The most tokens one block gets (the rest stays plain): each becomes a
 * run of its own in the text, the markup and the frontend's layout. */
#define LATTICE_CODE_HIGHLIGHT_MAX_SPANS (16384)

/* One token of a code block: [start, end) in bytes. */
typedef struct
{
	gsize start;
	gsize end;
	guint token;   /* LatticeCodeToken */
} LatticeCodeSpan;

G_GNUC_INTERNAL gboolean
lattice_code_language_known(
	const gchar *language
);

G_GNUC_INTERNAL GArray *
lattice_code_highlight(
	const gchar *language,
	const gchar *text,
	gsize        len
);

G_GNUC_INTERNAL const gchar *
lattice_code_token_class(
	guint token
);

G_END_DECLS

#endif /* LATTICE_CODE_HIGHLIGHT_PRIVATE_H */
