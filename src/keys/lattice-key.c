/* lattice-key.c - key names as Emacs prints them, fuzzy matching
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Key names.  The keymap (lattice-keymap.c) and the minibuffer
 * (lattice-minibuffer.c) work on keys by their canonical name, the way
 * Emacs (and gsurf) print them, so neither depends on a toolkit:
 *
 *   - modifiers as prefixes in the order C- (Ctrl), M- (Alt), s- (Super):
 *     "C-x", "M-x", "C-M-f";
 *   - a character carries Shift in itself: "G" is Shift+g, "C-P" is
 *     Ctrl+Shift+p, ":" is the colon whatever it took to type it;
 *   - named keys: SPC, TAB, RET, ESC, DEL (BackSpace), and the toolkit's
 *     own names for the rest (Left, Up, Home, Page_Down, Delete, F5);
 *     Shift is explicit on them ("S-TAB").
 *
 * A frontend turns its key event into a name with lattice_key_name():
 * the character the key typed (with Shift, without Ctrl's control
 * codes), or the name of a key that types none, and the modifiers.
 *
 * Fuzzy matching (lattice_fuzzy_match()) is orderless, as fzf with
 * Emacs's orderless style: the query is split on spaces into terms, and
 * the text matches when each term's characters occur in it in order,
 * ignoring case, terms in any order.  Scoring follows fzf: a character
 * at the start of a word or right after the previous match scores more,
 * and every character skipped costs a little.
 */

#include "lattice.h"

#include <string.h>

/* Scores (fzf's spirit, small integers). */
#define SCORE_MATCH        (16)
#define SCORE_WORD_START   (12)
#define SCORE_CONSECUTIVE  (10)
#define SCORE_FIRST_CHAR   (8)
#define PENALTY_GAP        (1)
#define MAX_FUZZY_CHARS    (1024)

GType
lattice_key_modifiers_get_type(void)
{
	static gsize type_id = 0;
	static const GFlagsValue values[] = {
		{ LATTICE_KEY_NONE, "LATTICE_KEY_NONE", "none" },
		{ LATTICE_KEY_CTRL, "LATTICE_KEY_CTRL", "ctrl" },
		{ LATTICE_KEY_ALT, "LATTICE_KEY_ALT", "alt" },
		{ LATTICE_KEY_SHIFT, "LATTICE_KEY_SHIFT", "shift" },
		{ LATTICE_KEY_SUPER, "LATTICE_KEY_SUPER", "super" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_flags_register_static(g_intern_static_string("LatticeKeyModifiers"), values));
	return type_id;
}

/* A toolkit's name for a key that types nothing, as Emacs spells it. */
static const gchar *
canonical_named(
	const gchar *named
){
	static const struct
	{
		const gchar *from;
		const gchar *to;
	} names[] = {
		{ "space", "SPC" },        { " ", "SPC" },          { "Return", "RET" },     { "KP_Enter", "RET" },
		{ "Enter", "RET" },        { "Tab", "TAB" },        { "ISO_Left_Tab", "TAB" }, { "KP_Tab", "TAB" },
		{ "Escape", "ESC" },       { "BackSpace", "DEL" },  { "Prior", "Page_Up" },  { "Next", "Page_Down" },
		{ "KP_Up", "Up" },         { "KP_Down", "Down" },   { "KP_Left", "Left" },   { "KP_Right", "Right" },
		{ "KP_Home", "Home" },     { "KP_End", "End" },     { "KP_Delete", "Delete" }, { "KP_Page_Up", "Page_Up" },
		{ "KP_Page_Down", "Page_Down" },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(names); i++)
		if (strcmp(named, names[i].from) == 0)
			return names[i].to;
	return named;
}

/**
 * lattice_key_name:
 * @character: the character the key typed (Shift applied, Ctrl not:
 *   'x' for Ctrl+x, 'P' for Ctrl+Shift+p), or 0
 * @named: (nullable): the key's name when it types no character
 *   ("Return", "Escape", "Left", "F5"; GDK's spelling, or the canonical
 *   one), or %NULL
 * @modifiers: the modifiers held
 *
 * The key's canonical name ("C-x", "M-RET", "SPC", "G", "S-TAB").  Shift
 * is dropped from a character (it is in the character) and kept on a
 * named key.  A space typed as a character is "SPC".
 *
 * Returns: (transfer full) (nullable): the name, or %NULL for a key that
 *   names nothing (a bare modifier, no character and no name)
 */
gchar *
lattice_key_name(
	gunichar             character,
	const gchar         *named,
	LatticeKeyModifiers  modifiers
){
	GString *out;
	gboolean is_named;
	gchar utf8[8];
	const gchar *base;

	if (character == ' ')
	{
		named = "SPC";
		character = 0;
	}
	if (character != 0 && g_unichar_isprint(character))
	{
		gint n = g_unichar_to_utf8(character, utf8);

		utf8[n] = '\0';
		base = utf8;
		is_named = FALSE;
	}
	else if (named != NULL && *named != '\0')
	{
		/* a bare modifier never names a key */
		if (g_str_has_prefix(named, "Shift_") || g_str_has_prefix(named, "Control_") ||
		    g_str_has_prefix(named, "Alt_") || g_str_has_prefix(named, "Meta_") ||
		    g_str_has_prefix(named, "Super_") || g_str_has_prefix(named, "Hyper_") ||
		    strcmp(named, "ISO_Level3_Shift") == 0 || strcmp(named, "Caps_Lock") == 0)
			return NULL;
		base = canonical_named(named);
		/* a one-character name types that character */
		is_named = g_utf8_strlen(base, -1) > 1;
	}
	else
		return NULL;

	out = g_string_new(NULL);
	if (modifiers & LATTICE_KEY_CTRL)
		g_string_append(out, "C-");
	if (modifiers & LATTICE_KEY_ALT)
		g_string_append(out, "M-");
	if ((modifiers & LATTICE_KEY_SHIFT) && is_named)
		g_string_append(out, "S-");
	if (modifiers & LATTICE_KEY_SUPER)
		g_string_append(out, "s-");
	g_string_append(out, base);
	return g_string_free(out, FALSE);
}

/* Whether @key is one canonical key name (modifier prefixes, then one
 * character or a name of letters, digits and '_'). */
static gboolean
key_is_valid(
	const gchar *key
){
	const gchar *p = key;
	const gchar *rest;

	while (p[0] != '\0' && p[1] == '-' && p[2] != '\0' && strchr("CMSs", p[0]) != NULL)
		p += 2;
	rest = p;
	if (*rest == '\0' || !g_utf8_validate(rest, -1, NULL))
		return FALSE;
	if (g_utf8_strlen(rest, -1) == 1)
		return g_unichar_isprint(g_utf8_get_char(rest)) && !g_unichar_isspace(g_utf8_get_char(rest));
	for (; *rest != '\0'; rest++)
		if (!g_ascii_isalnum(*rest) && *rest != '_')
			return FALSE;
	return strlen(p) <= 32;
}

/**
 * lattice_key_sequence_is_valid:
 * @sequence: keys separated by single spaces ("C-x C-f", "SPC b b")
 *
 * Returns: whether @sequence is one to eight canonical key names
 */
gboolean
lattice_key_sequence_is_valid(
	const gchar *sequence
){
	g_auto(GStrv) keys = NULL;
	guint i;

	if (sequence == NULL || *sequence == '\0' || strlen(sequence) > 256)
		return FALSE;
	keys = g_strsplit(sequence, " ", -1);
	if (g_strv_length(keys) > 8)
		return FALSE;
	for (i = 0; keys[i] != NULL; i++)
		if (!key_is_valid(keys[i]))
			return FALSE;
	return TRUE;
}

/* Whether the character before @i in @chars starts a word there. */
static gboolean
word_start(
	const gunichar *chars,
	guint           i
){
	gunichar before;

	if (i == 0)
		return TRUE;
	before = chars[i - 1];
	if (!g_unichar_isalnum(before))
		return TRUE;
	/* camelCase: a capital after a lower-case letter */
	return g_unichar_isupper(chars[i]) && g_unichar_islower(before);
}

/*
 * match_term:
 *
 * Matches one term (lower-cased characters) against @text's characters
 * (and their lower-case @folded copy), greedily from the left but
 * preferring a word start when the next occurrence of the character is
 * at one.  Adds the positions to @positions and returns the score, or -1.
 */
static gint
match_term(
	const gunichar *term,
	guint           term_len,
	const gunichar *chars,
	const gunichar *folded,
	guint           len,
	GArray         *positions
){
	guint t;
	guint i;
	gint score;
	gint last;

	score = 0;
	last = -1;
	i = 0;
	for (t = 0; t < term_len; t++)
	{
		guint found = len;
		guint j;

		for (j = i; j < len; j++)
			if (folded[j] == term[t])
			{
				found = j;
				break;
			}
		if (found == len)
			return -1;
		/* a later occurrence at a word start beats a mid-word one, when
		 * the previous match is not right before this one */
		if (!(last >= 0 && (guint)last + 1 == found) && !word_start(chars, found))
			for (j = found + 1; j < len; j++)
				if (folded[j] == term[t] && word_start(chars, j))
				{
					found = j;
					break;
				}
		score += SCORE_MATCH;
		if (word_start(chars, found))
			score += SCORE_WORD_START;
		if (found == 0)
			score += SCORE_FIRST_CHAR;
		if (last >= 0 && (guint)last + 1 == found)
			score += SCORE_CONSECUTIVE;
		else if (last >= 0)
			score -= PENALTY_GAP * (gint)MIN(found - (guint)last - 1, 32u);
		if (positions != NULL)
			g_array_append_val(positions, found);
		last = (gint)found;
		i = found + 1;
	}
	return score;
}

/**
 * lattice_fuzzy_match:
 * @query: what was typed: terms separated by spaces (none: everything
 *   matches with score 0)
 * @text: the candidate
 * @score: (out) (optional): the score, higher is better
 * @positions: (nullable) (element-type guint): appended with the
 *   character offsets of @text that matched, ascending, for
 *   highlighting
 *
 * Orderless fuzzy matching (see the top of this file).  At most 1024
 * characters of @text are looked at.
 *
 * Returns: whether every term matches
 */
gboolean
lattice_fuzzy_match(
	const gchar *query,
	const gchar *text,
	gint        *score,
	GArray      *positions
){
	g_auto(GStrv) terms = NULL;
	g_autofree gunichar *chars = NULL;
	g_autofree gunichar *folded = NULL;
	g_autoptr(GArray) found = NULL;
	glong len = 0;
	gint total;
	guint i;

	if (score != NULL)
		*score = 0;
	if (query == NULL || text == NULL || !g_utf8_validate(text, -1, NULL) || !g_utf8_validate(query, -1, NULL))
		return query == NULL || *query == '\0';
	chars = g_utf8_to_ucs4_fast(text, -1, &len);
	len = MIN(len, MAX_FUZZY_CHARS);
	folded = g_new(gunichar, (gsize)len + 1);
	for (i = 0; i < (guint)len; i++)
		folded[i] = g_unichar_tolower(chars[i]);
	terms = g_strsplit_set(query, " \t", -1);
	found = g_array_new(FALSE, FALSE, sizeof(guint));
	total = 0;
	for (i = 0; terms[i] != NULL; i++)
	{
		g_autofree gunichar *term = NULL;
		glong term_len = 0;
		glong k;
		gint s;

		if (*terms[i] == '\0')
			continue;
		term = g_utf8_to_ucs4_fast(terms[i], -1, &term_len);
		for (k = 0; k < term_len; k++)
			term[k] = g_unichar_tolower(term[k]);
		s = match_term(term, (guint)term_len, chars, folded, (guint)len, found);
		if (s < 0)
			return FALSE;
		total += s;
	}
	if (score != NULL)
		*score = total;
	if (positions != NULL && found->len > 0)
	{
		/* ascending (insertion sort: a handful of positions), without
		 * repeats (two terms may hit one character) */
		{
			guint *p = (guint *)(void *)found->data;
			guint a;
			guint b;

			for (a = 1; a < found->len; a++)
			{
				guint v = p[a];

				for (b = a; b > 0 && p[b - 1] > v; b--)
					p[b] = p[b - 1];
				p[b] = v;
			}
			for (a = 0; a < found->len; a++)
				if (a == 0 || p[a] != p[a - 1])
					g_array_append_val(positions, p[a]);
		}
	}
	return TRUE;
}
