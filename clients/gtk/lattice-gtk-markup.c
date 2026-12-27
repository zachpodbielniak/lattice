/* lattice-gtk-markup.c - library markup and short texts, without GTK
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * GLib only (no GTK, no Pango), so tests/test-gtk-markup.c compiles it in.
 * lattice_gtk_markup_parses() (lattice-gtk-timeline.c) strips the links
 * with this, then asks Pango.  The rest is what lattice-gtk-touch.c needs
 * to know about texts: the link at a place of a label, the word at a
 * place of a field, a tooltip said to a finger.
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

/* The end of the "&…;" at @p (or of one plain character), and how many
 * bytes of the shown text it stands for. */
static const gchar *
shown_unit(
	const gchar *p,
	gsize       *bytes
){
	static const struct
	{
		const gchar *entity;
		gsize        bytes;
	} named[] = {
		{ "&amp;", 1 }, { "&lt;", 1 }, { "&gt;", 1 }, { "&quot;", 1 }, { "&apos;", 1 }
	};
	guint i;

	*bytes = 1;
	if (*p != '&')
		return p + 1;
	for (i = 0; i < G_N_ELEMENTS(named); i++)
		if (g_str_has_prefix(p, named[i].entity))
			return p + strlen(named[i].entity);
	if (p[1] == '#')
	{
		gboolean hex = p[2] == 'x';
		gchar *end = NULL;
		guint64 code = g_ascii_strtoull(p + (hex ? 3 : 2), &end, hex ? 16 : 10);

		if (*end == ';' && code > 0 && code <= 0x10ffff)
		{
			gchar utf8[6];

			*bytes = (gsize)g_unichar_to_utf8((gunichar)code, utf8);
			return end + 1;
		}
	}
	return p + 1;
}

/* @text[0..@length] with its entities as the characters they stand for. */
static gchar *
unescape(
	const gchar *text,
	gsize        length
){
	g_autoptr(GString) out = g_string_sized_new(length);
	const gchar *p = text;
	const gchar *end = text + length;

	while (p < end)
	{
		gsize bytes;
		const gchar *next = shown_unit(p, &bytes);

		if (*p != '&' || next == p + 1)
			g_string_append_c(out, *p);
		else if (p[1] == '#')
			g_string_append_unichar(out, (gunichar)g_ascii_strtoull(p + (p[2] == 'x' ? 3 : 2), NULL,
			                                                        p[2] == 'x' ? 16 : 10));
		else
			g_string_append_c(out, p[1] == 'a' ? (p[2] == 'm' ? '&' : '\'') : p[1] == 'l' ? '<' : p[1] == 'g' ? '>' : '"');
		p = MIN(next, end);
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * lattice_gtk_markup_link_at:
 * @markup: a label's markup
 * @index: a byte of the text it shows (pango_layout_xy_to_index())
 *
 * GtkLabel knows its links, but tells only the one under the pointer; a
 * finger has none.
 *
 * Returns: (transfer full) (nullable): where the link at @index goes, or
 *   %NULL when there is none
 */
gchar *
lattice_gtk_markup_link_at(
	const gchar *markup,
	gsize        index
){
	const gchar *p = markup;
	const gchar *href = NULL;
	gsize href_length = 0;
	gsize at = 0;

	g_return_val_if_fail(markup != NULL, NULL);
	while (*p != '\0')
	{
		gsize bytes;
		const gchar *next;

		if (*p == '<')
		{
			const gchar *close = strchr(p, '>');

			if (close == NULL)
				return NULL;
			if (g_str_has_prefix(p, "<a href=\""))
			{
				href = p + strlen("<a href=\"");
				close = strstr(href, "\">");
				if (close == NULL)
					return NULL;
				href_length = (gsize)(close - href);
				close++;
			}
			else if (g_str_has_prefix(p, "</a>"))
				href = NULL;
			p = close + 1;
			continue;
		}
		next = shown_unit(p, &bytes);
		if (index >= at && index < at + bytes)
			return href != NULL ? unescape(href, href_length) : NULL;
		at += bytes;
		p = next;
	}
	return NULL;
}

/**
 * lattice_gtk_text_word_at:
 * @text: a text
 * @position: a place in it, in characters
 * @start: (out): where the word there starts
 * @end: (out): where it ends; @start when there is none
 *
 * A word is letters, digits and what joins them inside one (an
 * apostrophe, and the signs of an address: ".", "-", "_", "@", ":", "/"),
 * so holding a user ID, a room address or a link takes all of it.
 */
void
lattice_gtk_text_word_at(
	const gchar *text,
	gint         position,
	gint        *start,
	gint        *end
){
	g_autofree gunichar *chars = NULL;
	glong length = 0;
	gint from;
	gint to;

	g_return_if_fail(text != NULL && start != NULL && end != NULL);
	chars = g_utf8_to_ucs4_fast(text, -1, &length);
	position = CLAMP(position, 0, (gint)length);
	from = to = position;
#define JOINS(c) (g_unichar_isalnum(c) || g_unichar_ismark(c) || ((c) < 128 && strchr("'._-@:/#!?=&%+~$", (gint)(c)) != NULL))
	while (from > 0 && JOINS(chars[from - 1]))
		from--;
	while (to < (gint)length && JOINS(chars[to]))
		to++;
	/* what ends a sentence is no part of its last word */
	while (to > from && chars[to - 1] < 128 && strchr(".:!?'", (gint)chars[to - 1]) != NULL)
		to--;
#undef JOINS
	/* on the full stop itself */
	if (to < position && from < to && position - to > 1)
		from = to = position;
	*start = from;
	*end = to;
}

/* Whether @inside, the last brackets of a tooltip, says a key or a mouse. */
static gboolean
is_key_hint(
	const gchar *inside
){
	static const gchar * const says[] = {
		"Ctrl", "Alt+", "Shift+", "Enter", "Escape", "Space", "click", "scroll"
	};
	guint i;

	if (g_utf8_strlen(inside, -1) <= 1)
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(says); i++)
		if (strstr(inside, says[i]) != NULL)
			return TRUE;
	return FALSE;
}

/**
 * lattice_gtk_text_for_touch:
 * @text: a tooltip or a placeholder
 *
 * Without the key it ends with ("Send (Enter)"), and with a finger where
 * it speaks of a mouse ("Click to add yours; right-click for more").
 *
 * Returns: (transfer full): what to show where there is neither
 */
gchar *
lattice_gtk_text_for_touch(
	const gchar *text
){
	static const gchar * const words[][2] = {
		{ "Right-click for ", "Hold for " }, { "right-click for ", "hold for " }, { "Click to ", "Tap to " }
	};
	g_autoptr(GString) said = NULL;
	guint i;

	g_return_val_if_fail(text != NULL, NULL);
	said = g_string_new(text);
	if (said->len > 0 && said->str[said->len - 1] == ')')
	{
		const gchar *open = g_strrstr(said->str, " (");

		if (open != NULL)
		{
			g_autofree gchar *inside = g_strndup(open + 2, strlen(open + 2) - 1);

			if (is_key_hint(inside))
				g_string_truncate(said, (gsize)(open - said->str));
		}
	}
	for (i = 0; i < G_N_ELEMENTS(words); i++)
		g_string_replace(said, words[i][0], words[i][1], 0);
	return g_string_free(g_steal_pointer(&said), FALSE);
}
