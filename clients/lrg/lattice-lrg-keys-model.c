/* lattice-lrg-keys-model.c - a key press as the library names it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The window reports a key twice: as a code (where it is on the board) and
 * as the character it types.  Characters typed alone are named after the
 * character, so every layout works.  Everything else (Return, F5, and any
 * key with Ctrl, Alt or Super) is named here from the code, using what the
 * layout prints on that key when the window system tells.
 */

#include "lattice-lrg-models.h"

#include <string.h>

/* The codes GLFW and raylib give keys that type nothing. */
static const struct { gint code; const gchar *name; } named_keys[] = {
	{ 32, "SPC" }, { 256, "ESC" }, { 257, "RET" }, { 258, "TAB" }, { 259, "DEL" }, { 260, "Insert" },
	{ 261, "Delete" }, { 262, "Right" }, { 263, "Left" }, { 264, "Down" }, { 265, "Up" }, { 266, "Page_Up" },
	{ 267, "Page_Down" }, { 268, "Home" }, { 269, "End" }, { 335, "RET" },
	{ 290, "F1" }, { 291, "F2" }, { 292, "F3" }, { 293, "F4" }, { 294, "F5" }, { 295, "F6" }, { 296, "F7" },
	{ 297, "F8" }, { 298, "F9" }, { 299, "F10" }, { 300, "F11" }, { 301, "F12" }
};

/*
 * The canonical name of a key press that types no character by itself, or
 * NULL for one that does (its character comes too) and for modifier keys.
 */
gchar *
lattice_lrg_key_name(
	gint         code,
	const gchar *layout_name,
	gboolean     ctrl,
	gboolean     alt,
	gboolean     shift,
	gboolean     super
){
	static const gchar plain[] = "`1234567890-=[]\\;',./";
	static const gchar shifted[] = "~!@#$%^&*()_+{}|:\"<>?";
	LatticeKeyModifiers mods = LATTICE_KEY_NONE;
	const gchar *at;
	gunichar c;
	guint i;

	if (ctrl)
		mods |= LATTICE_KEY_CTRL;
	if (alt)
		mods |= LATTICE_KEY_ALT;
	for (i = 0; i < G_N_ELEMENTS(named_keys); i++)
	{
		if (named_keys[i].code != code)
			continue;
		/* a plain space types itself */
		if (code == 32 && !ctrl && !alt)
			return NULL;
		return lattice_key_name(0, named_keys[i].name, shift ? mods | LATTICE_KEY_SHIFT : mods);
	}

	/* AltGr arrives as Ctrl+Alt on some layouts and types a character;
	 * Super belongs to the desktop */
	if ((!ctrl && !alt) || super || code < 33 || code > 255)
		return NULL;
	if (layout_name != NULL && g_utf8_validate(layout_name, -1, NULL) && g_utf8_strlen(layout_name, -1) == 1 &&
	    /* a Greek or Cyrillic layout: shortcuts go by where the key is */
	    (code < 'A' || code > 'Z' || g_utf8_get_char(layout_name) < 0x250))
		c = g_utf8_get_char(layout_name);
	else
		c = (gunichar)g_ascii_tolower(code);
	if (!g_unichar_isgraph(c))
		return NULL;
	/* what Shift makes of a sign or a digit is the layout's secret: the
	 * usual one is a better guess than leaving the Shift out */
	if (shift && c < 0x80 && (at = strchr(plain, (gint)c)) != NULL)
		c = (gunichar)shifted[at - plain];
	else
		c = shift ? g_unichar_toupper(c) : g_unichar_tolower(c);
	return lattice_key_name(c, NULL, mods);
}

/* The canonical name of a typed character. */
gchar *
lattice_lrg_char_name(
	gunichar c,
	gboolean alt
){
	if (c == ' ')
		return lattice_key_name(0, "SPC", alt ? LATTICE_KEY_ALT : LATTICE_KEY_NONE);
	if (c < 0x20 || c == 0x7f)
		return NULL;
	return lattice_key_name(c, NULL, alt ? LATTICE_KEY_ALT : LATTICE_KEY_NONE);
}

/*
 * A digit of a count before a command (5k, 12 C-y).  Returns whether @key
 * was one; 0 only continues a count, by itself it is a key like any other.
 */
gboolean
lattice_lrg_count_feed(
	guint       *count,
	const gchar *key
){
	if (key == NULL || key[0] < '0' || key[0] > '9' || key[1] != '\0' || (key[0] == '0' && *count == 0))
		return FALSE;
	*count = MIN(*count * 10 + (guint)(key[0] - '0'), 9999u);
	return TRUE;
}
