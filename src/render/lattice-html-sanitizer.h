/* lattice-html-sanitizer.h - allowlist sanitizer for inbound formatted_body
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_HTML_SANITIZER_H
#define LATTICE_HTML_SANITIZER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "render/lattice-rich-text.h"

G_BEGIN_DECLS

/**
 * LATTICE_HTML_MAX_INPUT:
 *
 * Bytes of a `formatted_body` the sanitizer reads; the rest is ignored
 * and the result is marked truncated.  A Matrix event is at most 64 KiB.
 */
#define LATTICE_HTML_MAX_INPUT (256 * 1024)

/**
 * LATTICE_HTML_MAX_OUTPUT:
 *
 * Bytes of sanitized HTML the sanitizer writes before it stops, closes
 * every open element and marks the result truncated.
 */
#define LATTICE_HTML_MAX_OUTPUT (1024 * 1024)

/**
 * LATTICE_HTML_MAX_DEPTH:
 *
 * Deepest nesting of allowed elements kept; deeper tags are dropped and
 * their content kept as text.
 */
#define LATTICE_HTML_MAX_DEPTH (100)

/**
 * LATTICE_HTML_EMOTICON_MAX_HEIGHT:
 *
 * Largest `height` kept on a custom emoji (`<img data-mx-emoticon>`), in
 * pixels; a larger or non-numeric one is dropped (frontends draw custom
 * emoji at text height anyway).
 */
#define LATTICE_HTML_EMOTICON_MAX_HEIGHT (256)

LatticeRichText *
lattice_html_sanitize(
	const gchar *html,
	gssize       length,
	const gchar *monospace_family
);

gboolean
lattice_html_tag_is_allowed(
	const gchar *tag
);

gboolean
lattice_html_link_is_allowed(
	const gchar *url
);

G_END_DECLS

#endif /* LATTICE_HTML_SANITIZER_H */
