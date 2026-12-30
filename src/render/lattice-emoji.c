/* lattice-emoji.c - emoji shortcodes and search
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The table (lattice-emoji-table.c) is generated from Unicode's emoji
 * test data and GitHub's gemoji aliases by tools/lattice-gen-emoji-table.sh:
 * every fully-qualified emoji without skin-tone variants, in CLDR order,
 * with its CLDR short name and shortcodes ("thumbs_up", "+1",
 * "thumbsup").  A linear scan is fast enough for a couple of thousand
 * rows on a keystroke.
 */

#include "lattice.h"
#include "render/lattice-emoji-private.h"

#include <string.h>

#define MAX_SHORTCODE (64)

/**
 * lattice_emoji_get_n_emoji:
 *
 * Returns: the number of emoji in the table
 */
guint
lattice_emoji_get_n_emoji(void)
{
	return lattice_emoji_n_rows;
}

/* Whether @code is one of the space-separated words of @codes. */
static gboolean
codes_contain(
	const gchar *codes,
	const gchar *code,
	gsize        len
){
	const gchar *p;

	p = codes;
	while (*p != '\0')
	{
		const gchar *end;

		end = strchr(p, ' ');
		if (end == NULL)
			end = p + strlen(p);
		if ((gsize)(end - p) == len && strncmp(p, code, len) == 0)
			return TRUE;
		p = (*end == ' ') ? end + 1 : end;
	}
	return FALSE;
}

static gboolean
codes_have_prefix(
	const gchar *codes,
	const gchar *prefix
){
	const gchar *p;
	gsize n;

	n = strlen(prefix);
	p = codes;
	while (p != NULL && *p != '\0')
	{
		if (strncmp(p, prefix, n) == 0)
			return TRUE;
		p = strchr(p, ' ');
		if (p != NULL)
			p++;
	}
	return FALSE;
}

/* The first shortcode of a row. */
static gchar *
first_code(
	const gchar *codes
){
	const gchar *sp;

	sp = strchr(codes, ' ');
	return (sp != NULL) ? g_strndup(codes, sp - codes) : g_strdup(codes);
}

static const gchar *
lookup_len(
	const gchar *code,
	gsize        len
){
	guint i;

	if (len == 0 || len > MAX_SHORTCODE)
		return NULL;
	for (i = 0; i < lattice_emoji_n_rows; i++)
	{
		if (codes_contain(lattice_emoji_rows[i].codes, code, len))
			return lattice_emoji_rows[i].glyph;
	}
	return NULL;
}

/**
 * lattice_emoji_lookup:
 * @shortcode: a shortcode, with or without the surrounding colons
 *   ("thumbs_up", ":+1:")
 *
 * Returns: (transfer none) (nullable): the emoji, or %NULL if unknown
 */
const gchar *
lattice_emoji_lookup(
	const gchar *shortcode
){
	gsize len;

	if (shortcode == NULL)
		return NULL;
	if (shortcode[0] == ':')
		shortcode++;
	len = strlen(shortcode);
	if (len > 0 && shortcode[len - 1] == ':')
		len--;
	return lookup_len(shortcode, len);
}

/* The next character of @p that tells emoji apart: neither a variation
 * selector nor a skin tone.  0 at the end; @p is after it. */
static gunichar
next_significant(
	const gchar **p
){
	while (**p != '\0')
	{
		gunichar c = g_utf8_get_char(*p);

		*p = g_utf8_next_char(*p);
		if (c != 0xfe0f && (c < 0x1f3fb || c > 0x1f3ff))
			return c;
	}
	return 0;
}

static gboolean
same_emoji(
	const gchar *a,
	const gchar *b
){
	gunichar c;

	do
	{
		c = next_significant(&a);
		if (c != next_significant(&b))
			return FALSE;
	}
	while (c != 0);
	return TRUE;
}

/**
 * lattice_emoji_describe:
 * @emoji: (nullable): a text, for example a reaction's key
 *
 * What a single emoji is called.  One with a skin tone has the name of
 * the one without, and a missing or extra variation selector (U+FE0F)
 * does not matter.
 *
 * Returns: (transfer full) (nullable): its first shortcode with colons
 *   (":thumbs_up:"), or %NULL when @emoji is not exactly one emoji
 */
gchar *
lattice_emoji_describe(
	const gchar *emoji
){
	const gchar *p = emoji;
	guint i;

	if (emoji == NULL || !g_utf8_validate(emoji, -1, NULL) || next_significant(&p) == 0)
		return NULL;
	for (i = 0; i < lattice_emoji_n_rows; i++)
	{
		if (same_emoji(lattice_emoji_rows[i].glyph, emoji))
		{
			g_autofree gchar *code = first_code(lattice_emoji_rows[i].codes);

			return g_strdup_printf(":%s:", code);
		}
	}
	return NULL;
}

static gboolean
is_code_char(
	gchar c
){
	return g_ascii_isalnum(c) || c == '_' || c == '+' || c == '-';
}

/**
 * lattice_emoji_expand_shortcodes:
 * @text: composer text
 *
 * Replaces every known `:shortcode:` with its emoji; unknown ones stay as
 * typed.
 *
 * Returns: (transfer full): the expanded text
 */
gchar *
lattice_emoji_expand_shortcodes(
	const gchar *text
){
	GString *out;
	const gchar *p;

	if (text == NULL)
		return g_strdup("");
	out = g_string_sized_new(strlen(text));
	p = text;
	while (*p != '\0')
	{
		if (*p == ':')
		{
			const gchar *q;
			const gchar *glyph;

			q = p + 1;
			while (is_code_char(*q))
				q++;
			if (*q == ':' && q > p + 1 && (glyph = lookup_len(p + 1, q - (p + 1))) != NULL)
			{
				g_string_append(out, glyph);
				p = q + 1;
				continue;
			}
		}
		g_string_append_c(out, *p);
		p++;
	}
	return g_string_free(out, FALSE);
}

static LatticeCompletionItem *
make_item(
	guint row
){
	g_autofree gchar *code = first_code(lattice_emoji_rows[row].codes);
	g_autofree gchar *detail = g_strdup_printf(":%s: %s", code, lattice_emoji_rows[row].name);

	return lattice_completion_item_new(LATTICE_COMPLETION_KIND_EMOJI, lattice_emoji_rows[row].glyph, detail,
	                                   lattice_emoji_rows[row].glyph);
}

/**
 * lattice_emoji_list:
 *
 * Every emoji, in CLDR order, for a picker.
 *
 * Returns: (transfer full): a #GListModel of #LatticeCompletionItem
 *   (label and replacement: the glyph; detail: ":code: name")
 */
GListModel *
lattice_emoji_list(void)
{
	GListStore *store = g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM);
	g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; i < lattice_emoji_n_rows; i++)
		g_ptr_array_add(all, make_item(i));
	g_list_store_splice(store, 0, 0, all->pdata, all->len);
	return G_LIST_MODEL(store);
}

/**
 * lattice_emoji_search:
 * @query: what was typed after ':' (case-insensitive)
 * @max_results: most results; 0 for %LATTICE_COMPLETION_MAX_RESULTS
 *
 * Emoji whose shortcodes start with @query, in CLDR order, then those
 * whose name or shortcodes contain it.
 *
 * Returns: (transfer full): a #GListModel of #LatticeCompletionItem
 *   (label and replacement: the glyph; detail: ":code: name")
 */
GListModel *
lattice_emoji_search(
	const gchar *query,
	guint        max_results
){
	GListStore *store;
	g_autofree gchar *q = NULL;
	g_autofree gboolean *taken = NULL;
	guint count;
	guint i;

	store = g_list_store_new(LATTICE_TYPE_COMPLETION_ITEM);
	if (query == NULL || *query == '\0' || strlen(query) > MAX_SHORTCODE)
		return G_LIST_MODEL(store);
	if (max_results == 0 || max_results > LATTICE_COMPLETION_MAX_RESULTS)
		max_results = LATTICE_COMPLETION_MAX_RESULTS;
	q = g_ascii_strdown(query, -1);
	taken = g_new0(gboolean, lattice_emoji_n_rows);
	count = 0;

	/* 1. shortcode prefix */
	for (i = 0; i < lattice_emoji_n_rows && count < max_results; i++)
	{
		if (codes_have_prefix(lattice_emoji_rows[i].codes, q))
		{
			LatticeCompletionItem *item;

			item = make_item(i);
			g_list_store_append(store, item);
			g_object_unref(item);
			taken[i] = TRUE;
			count++;
		}
	}
	/* 2. anywhere in the name or the codes */
	for (i = 0; i < lattice_emoji_n_rows && count < max_results; i++)
	{
		if (taken[i])
			continue;
		if (strstr(lattice_emoji_rows[i].name, q) != NULL || strstr(lattice_emoji_rows[i].codes, q) != NULL)
		{
			LatticeCompletionItem *item;

			item = make_item(i);
			g_list_store_append(store, item);
			g_object_unref(item);
			count++;
		}
	}
	return G_LIST_MODEL(store);
}
