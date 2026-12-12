/* lattice-gtk-markup.h - checking library markup before a GtkLabel gets it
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

#endif /* LATTICE_GTK_MARKUP_H */
