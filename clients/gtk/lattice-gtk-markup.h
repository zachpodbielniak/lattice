/* lattice-gtk-markup.h - library markup and short texts, without GTK
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GLib only, so tests/test-gtk-markup.c can compile it in without GTK.
 */

#ifndef LATTICE_GTK_MARKUP_H
#define LATTICE_GTK_MARKUP_H

#include <glib.h>

gchar *
lattice_gtk_markup_strip_links(
	const gchar *markup
);

gchar *
lattice_gtk_markup_link_at(
	const gchar *markup,
	gsize        index
);

void
lattice_gtk_text_word_at(
	const gchar *text,
	gint         position,
	gint        *start,
	gint        *end
);

gchar *
lattice_gtk_text_for_touch(
	const gchar *text
);

#endif /* LATTICE_GTK_MARKUP_H */
