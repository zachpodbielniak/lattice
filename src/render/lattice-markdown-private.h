/* lattice-markdown-private.h - the composer renderer's shared tree walk (library only)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice-markdown.c owns the walk from a cmark node tree to the Matrix
 * HTML subset (escaping, mentions and pills, the link and image
 * allowlist) and the rules around it (UTF-8 repair, the size cap, "plain
 * text stays plain").  lattice-org.c builds a cmark tree from org markup
 * and hands it to the same walk, so both syntaxes send exactly what the
 * inbound sanitizer would display.
 */

#ifndef LATTICE_MARKDOWN_PRIVATE_H
#define LATTICE_MARKDOWN_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-markdown-private.h is internal to liblattice."
#endif

#include <glib.h>
#include <cmark.h>

G_BEGIN_DECLS

/*
 * LATTICE_MARKUP_UNDERLINE / LATTICE_MARKUP_STRIKE:
 *
 * The only on_enter values a CMARK_NODE_CUSTOM_INLINE may carry for the
 * walk to write it as markup (with on_exit "</u>" / "</del>").  Any
 * other custom inline is written as its children alone.
 */
#define LATTICE_MARKUP_UNDERLINE "<u>"
#define LATTICE_MARKUP_STRIKE    "<del>"

/*
 * LatticeMarkupWriter:
 * @text: the composer text, valid UTF-8, within the size cap
 * @names: (nullable): user id -> display name, for pills
 * @mentions: (nullable): user ids linked, appended in order, no repeats
 * @html: where the formatted_body is written
 * @plain: where the text as plain text is written (for the "no
 *   formatting" test)
 *
 * One syntax's renderer.  Returns whether anything beyond text and line
 * breaks was written.
 */
typedef gboolean (*LatticeMarkupWriter)(
	const gchar *text,
	GHashTable  *names,
	GPtrArray   *mentions,
	GString     *html,
	GString     *plain
);

gboolean
lattice_markup_walk_tree(
	cmark_node  *doc,
	GHashTable  *names,
	GPtrArray   *mentions,
	gboolean     inline_ok,
	gboolean     markdown_strike,
	GString     *html,
	GString     *plain
);

gboolean
lattice_markup_render(
	const gchar          *text,
	LatticeMarkupWriter   writer,
	GHashTable           *names,
	GPtrArray            *mentions,
	gchar               **body,
	gchar               **formatted_body
);

G_END_DECLS

#endif /* LATTICE_MARKDOWN_PRIVATE_H */
