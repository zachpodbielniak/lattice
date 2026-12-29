/* lattice-rich-text-private.h - building a LatticeRichText (library only)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not scanned for introspection.  The sanitizer and the
 * plain-text linkifier both produce their output through this builder,
 * so the plain text, the styled spans and the Pango markup can never
 * disagree: the markup is generated from the spans at the end, one
 * balanced <span> per run, and nothing a sender wrote is ever spliced
 * into it unescaped.
 */

#ifndef LATTICE_RICH_TEXT_PRIVATE_H
#define LATTICE_RICH_TEXT_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-rich-text-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

typedef struct _LatticeRichBuilder LatticeRichBuilder;

/* A quote's bar in a line prefix (the sanitizer writes it, blocks cut it). */
#define LATTICE_RICH_QUOTE_BAR  "\xe2\x96\x8e "   /* "▎ " */

LatticeRichBuilder *
lattice_rich_builder_new(
	gsize max_text
);

void
lattice_rich_builder_free(
	LatticeRichBuilder *builder
);

void
lattice_rich_builder_mark_code(
	LatticeRichBuilder *builder,
	gsize               start,
	gsize               end,
	const gchar        *language
);

/* The text from @start (before the break that precedes it) to @end is a
 * code block (<pre>); @language may be NULL.  Blocks are marked in text
 * order and never overlap. */
void
lattice_rich_builder_mark_pre(
	LatticeRichBuilder *builder,
	gsize               start,
	gsize               end,
	const gchar        *language
);

/* Appends @len bytes of valid UTF-8 with one style; control and bidi
 * override characters are dropped, pending breaks and the line prefix
 * are written first. */
void
lattice_rich_builder_append(
	LatticeRichBuilder *builder,
	const gchar        *text,
	gssize              len,
	guint               style,
	const gchar        *fg,
	const gchar        *bg,
	const gchar        *link
);

/* Requests that the next text start on a fresh line (@lines 1) or after
 * a blank line (@lines 2).  Breaks never appear at the very start or the
 * very end of the text. */
void
lattice_rich_builder_request_break(
	LatticeRichBuilder *builder,
	guint               lines
);

/* Writes an explicit newline now (a <br>, a newline inside <pre>). */
void
lattice_rich_builder_newline(
	LatticeRichBuilder *builder
);

/* The text written (DIM) at the start of every line from now on: quote
 * bars and list indentation. */
void
lattice_rich_builder_set_prefix(
	LatticeRichBuilder *builder,
	const gchar        *prefix
);

gboolean
lattice_rich_builder_at_line_start(
	LatticeRichBuilder *builder
);

gboolean
lattice_rich_builder_is_full(
	LatticeRichBuilder *builder
);

gsize
lattice_rich_builder_get_length(
	LatticeRichBuilder *builder
);

void
lattice_rich_builder_set_heading(
	LatticeRichBuilder *builder,
	guint               level
);

void
lattice_rich_builder_truncate(
	LatticeRichBuilder *builder,
	gsize               length
);

/* The text written so far (no pending breaks), for the anti-phishing
 * comparison of a link's text with its target. */
const gchar *
lattice_rich_builder_peek_text(
	LatticeRichBuilder *builder
);

void
lattice_rich_text_set_display_html_internal(
	LatticeRichText *self,
	gchar           *display
);

/* Consumes the builder. */
LatticeRichText *
lattice_rich_builder_finish(
	LatticeRichBuilder *builder,
	gchar              *html,
	const gchar        *monospace_family,
	gboolean            truncated
);

/* Copies @text with control characters (except newline and tab) and
 * bidi override characters removed.  @text must be valid UTF-8. */
gchar *
lattice_rich_strip_controls(
	const gchar *text,
	gssize       len
);

/* lattice_text_find_links(), counting the characters it looks at (tests
 * bound the work a message can cause; adds to @steps). */
GListModel *
lattice_text_find_links_internal(
	const gchar *text,
	guint64     *steps
);

/* How many steps finding this text's code tokens and quote blocks took. */
guint64
lattice_rich_text_get_steps_internal(
	LatticeRichText *self
);

G_END_DECLS

#endif /* LATTICE_RICH_TEXT_PRIVATE_H */
