/* lattice-emoji.h - emoji shortcodes and search
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EMOJI_H
#define LATTICE_EMOJI_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

guint
lattice_emoji_get_n_emoji(void);

const gchar *
lattice_emoji_lookup(
	const gchar *shortcode
);

gchar *
lattice_emoji_describe(
	const gchar *emoji
);

gchar *
lattice_emoji_expand_shortcodes(
	const gchar *text
);

GListModel *
lattice_emoji_list(void);

GListModel *
lattice_emoji_search(
	const gchar *query,
	guint        max_results
);

G_END_DECLS

#endif /* LATTICE_EMOJI_H */
