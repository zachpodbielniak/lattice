/* lattice-gtk-markup.c - checking library markup before a GtkLabel gets it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GLib only (no GTK, no Pango), so tests/test-gtk-markup.c compiles it in.
 * lattice_gtk_markup_parses() (lattice-gtk-timeline.c) strips the links
 * with this, then asks Pango.
 */

#include "lattice-gtk-markup.h"

#include <string.h>

/**
 * lattice_gtk_markup_strip_links:
 * @markup: library markup (balanced and escaped by construction)
 *
 * GtkLabel handles `<a href="…">` itself and pango_parse_markup() does
 * not know the tag, so a label's markup is validated without its links:
 * every `<a href="…">` and `</a>` is taken out, everything else is kept
 * byte for byte.  The link text stays.
 *
 * Returns: (transfer full) (nullable): @markup without its link tags, or
 *   %NULL when an `<a href="` is never closed (the markup cannot be
 *   trusted to parse)
 */
gchar *
lattice_gtk_markup_strip_links(
	const gchar *markup
){
	g_autoptr(GString) plain = NULL;
	const gchar *p;

	g_return_val_if_fail(markup != NULL, NULL);

	plain = g_string_sized_new(strlen(markup));
	p = markup;
	while (*p != '\0')
	{
		/* an opening tag: everything up to its closing quote and > goes */
		if (g_str_has_prefix(p, "<a href=\""))
		{
			const gchar *close = strstr(p, "\">");

			if (close == NULL)
				return NULL;
			p = close + 2;
			continue;
		}
		if (g_str_has_prefix(p, "</a>"))
		{
			p += 4;
			continue;
		}
		g_string_append_c(plain, *p);
		p++;
	}
	return g_string_free(g_steal_pointer(&plain), FALSE);
}
