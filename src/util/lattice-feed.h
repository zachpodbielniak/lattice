/* lattice-feed.h - RSS and Atom feeds as plain data
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_FEED_H
#define LATTICE_FEED_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* the largest feed text read, in bytes */
#define LATTICE_FEED_MAX_BYTES (512 * 1024)

/* the most items returned */
#define LATTICE_FEED_MAX_ITEMS (100)

/* the longest summary kept, in characters */
#define LATTICE_FEED_SUMMARY_MAX (300)

gchar *
lattice_feed_parse(
	const gchar  *text,
	gssize        length,
	guint         max_items,
	GError      **error
);

gint64
lattice_feed_parse_date(
	const gchar *text
);

G_END_DECLS

#endif /* LATTICE_FEED_H */
