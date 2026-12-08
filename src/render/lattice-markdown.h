/* lattice-markdown.h - composer Markdown to Matrix formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MARKDOWN_H
#define LATTICE_MARKDOWN_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_MARKDOWN_MAX_INPUT:
 *
 * Composer text longer than this many bytes is sent as plain text,
 * unrendered.
 */
#define LATTICE_MARKDOWN_MAX_INPUT (256 * 1024)

/**
 * LATTICE_MARKDOWN_FORMAT:
 *
 * The `format` value that goes with a `formatted_body`.
 */
#define LATTICE_MARKDOWN_FORMAT "org.matrix.custom.html"

gboolean
lattice_markdown_render(
	const gchar  *markdown,
	gchar       **body,
	gchar       **formatted_body
);

gboolean
lattice_markdown_render_mentions(
	const gchar  *markdown,
	GHashTable   *names,
	gchar       **body,
	gchar       **formatted_body,
	gchar      ***mentions
);

gboolean
lattice_markdown_next_mention(
	const gchar *text,
	gsize        from,
	gsize       *start,
	gsize       *end
);

gchar *
lattice_markdown_to_html(
	const gchar *markdown
);

G_END_DECLS

#endif /* LATTICE_MARKDOWN_H */
