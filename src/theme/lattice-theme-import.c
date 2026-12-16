/* lattice-theme-import.c - checking a theme file and storing it as the user's
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A JSON theme can only hold colours.  A CSS theme goes to GTK as it is,
 * and GTK's CSS can restyle or hide any part of the window and load other
 * files, so a CSS file is looked at before it is stored:
 *
 *   - one that could load a file (url(), @import) is refused (and if it was
 *     put in the theme folder by hand, only its colours are used:
 *     load_file() in lattice-theme.c);
 *   - one that holds anything but comments and plain `@define-color`
 *     lines is stored only once the user has agreed to it
 *     (%LATTICE_THEME_IMPORT_ALLOW_STYLES).
 *
 * What is stored is the text that was checked, never the file read again,
 * under a name made from the theme's own name.
 */

#include "lattice.h"
#include "theme/lattice-theme-private.h"

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <glib/gstdio.h>

/* the longest file name made from a theme's name, without the extension */
#define NICK_MAX (64)

static const gchar * const theme_extensions[] = { ".css", ".json" };

/**
 * lattice_theme_import_flags_get_type:
 *
 * Returns: the #GType of #LatticeThemeImportFlags
 */
GType
lattice_theme_import_flags_get_type(void)
{
	static const GFlagsValue values[] = {
		{ LATTICE_THEME_IMPORT_NONE, "LATTICE_THEME_IMPORT_NONE", "none" },
		{ LATTICE_THEME_IMPORT_ALLOW_STYLES, "LATTICE_THEME_IMPORT_ALLOW_STYLES", "allow-styles" },
		{ LATTICE_THEME_IMPORT_REPLACE, "LATTICE_THEME_IMPORT_REPLACE", "replace" },
		{ 0, NULL, NULL }
	};
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeThemeImportFlags"), values));
	return (GType)id;
}

/* ── looking at the CSS ──────────────────────────────────────────────── */

/* a space as CSS has it, without the form feed (refused below) */
static gboolean
is_space(
	gchar c
){
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/*
 * skip_color:
 *
 * @p is just after `@define-color`.  When a plain name and a colour
 * follow, up to the `;`, returns what comes after it, else NULL.  The
 * colour is made of words, numbers, `#hex`, `@other_color` and the colour
 * functions below; a quote, a brace, a comment or any other function is
 * not recognised.
 */
static const gchar *
skip_color(
	const gchar *p
){
	static const gchar * const functions[] = {
		"rgb", "rgba", "hsl", "hsla", "hwb", "lab", "lch", "oklab", "oklch", "color", "color-mix",
		"alpha", "shade", "mix", "lighter", "darker", NULL
	};
	const gchar *value;
	guint depth = 0;

	if (!is_space(*p))
		return NULL;
	while (is_space(*p))
		p++;
	if (!g_ascii_isalpha(*p) && *p != '_')
		return NULL;
	while (g_ascii_isalnum(*p) || *p == '_')
		p++;
	if (!is_space(*p))
		return NULL;
	while (is_space(*p))
		p++;

	for (value = p; *p != ';';)
	{
		if (g_ascii_isalpha(*p) || *p == '_')
		{
			const gchar *start = p;
			g_autofree gchar *word = NULL;

			while (g_ascii_isalnum(*p) || *p == '_' || *p == '-')
				p++;
			if (*p != '(')
				continue;
			word = g_strndup(start, (gsize)(p - start));
			if (!g_strv_contains(functions, word))
				return NULL;
			depth++;
			p++;
		}
		else if (*p == ')')
		{
			if (depth == 0)
				return NULL;
			depth--;
			p++;
		}
		else if (is_space(*p) || g_ascii_isdigit(*p) || (*p != '\0' && strchr(".,%+-#@", *p) != NULL) ||
		         (*p == '/' && p[1] != '*'))
			p++;
		else
			return NULL;
	}
	return (depth == 0 && p > value) ? p + 1 : NULL;
}

/*
 * lattice_theme_check_css_internal: see lattice-theme-private.h
 *
 * Reads the CSS the way GTK's tokenizer does as far as that matters here:
 * what is inside a comment or a string is neither a rule nor a function.
 * Whatever would leave a doubt about where those end (one that is never
 * closed, a string across a line break), and a backslash escape outside a
 * string, which can spell `url` or `import` in other letters, is refused
 * rather than guessed at.  That also keeps two endings from GTK that can
 * send its tokenizer into an endless loop: an escape or an open url( as
 * the last thing in the text.
 */
gboolean
lattice_theme_check_css_internal(
	const gchar  *css,
	gboolean     *styles,
	GError      **error
){
	const gchar *loads = "This theme loads other files (@import or url()), which lattice does not allow in a theme";
	const gchar *why = NULL;
	const gchar *p = css;

	*styles = FALSE;
	while (*p != '\0' && why == NULL)
	{
		const gchar *end;

		if (is_space(*p))
			p++;
		else if (g_ascii_iscntrl(*p))
			why = "This is not a usable CSS theme: it has control characters";
		else if (p[0] == '/' && p[1] == '*')
		{
			end = strstr(p + 2, "*/");
			if (end == NULL)
				why = "This is not a usable CSS theme: a comment is never closed";
			else
				p = end + 2;
		}
		else if (*p == '"' || *p == '\'')
		{
			*styles = TRUE;
			for (end = p + 1; *end != *p && *end != '\0' && *end != '\n' && *end != '\r' && *end != '\f'; end++)
			{
				/* an escaped character, the quote too; a line break stays one */
				if (*end == '\\' && end[1] != '\0' && end[1] != '\n' && end[1] != '\r' && end[1] != '\f')
					end++;
			}
			if (*end != *p)
				why = "This is not a usable CSS theme: a string is never closed";
			else
				p = end + 1;
		}
		else if (*p == '\\')
			why = "This theme uses backslash escapes, which can hide what it loads, so lattice does not allow them";
		else if (*p == '@')
		{
			if (g_ascii_strncasecmp(p + 1, "import", 6) == 0)
				why = loads;
			else if (strncmp(p + 1, "define-color", 12) == 0 && (end = skip_color(p + 13)) != NULL)
				p = end;
			else
			{
				*styles = TRUE;
				p++;
			}
		}
		else
		{
			/* anything ending in url right before a "(", whatever the
			 * characters before it make of the word */
			if (*p == '(' && p - css >= 3 && g_ascii_strncasecmp(p - 3, "url", 3) == 0)
				why = loads;
			*styles = TRUE;
			p++;
		}
	}
	if (why != NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, why);
	return why == NULL;
}

/* ── the name ────────────────────────────────────────────────────────── */

/*
 * nick_from_label:
 *
 * A file name from a theme's name: lowercase ASCII letters and digits
 * with single dashes between them ("Sunset Glow" is `sunset-glow`), so it
 * can be no path and no hidden file.  A name that does not survive that
 * (another script, no letters at all, very long) gets a checksum of the
 * whole name, so different names stay different and the same name always
 * gives the same file.
 */
static gchar *
nick_from_label(
	const gchar *label
){
	g_autofree gchar *ascii = g_str_to_ascii(label, "C");
	g_autofree gchar *sum = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	gboolean lossy;
	const gchar *p;
	gint unknown = 0;

	/* g_str_to_ascii() writes "?" for what it does not know */
	for (p = ascii; *p != '\0'; p++)
		unknown += (*p == '?');
	for (p = label; *p != '\0'; p++)
		unknown -= (*p == '?');
	for (p = ascii; *p != '\0'; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (out->len > 0 && out->str[out->len - 1] != '-')
			g_string_append_c(out, '-');
	}
	lossy = unknown > 0 || out->len > NICK_MAX;
	g_string_truncate(out, MIN(out->len, NICK_MAX));
	if (out->len > 0 && out->str[out->len - 1] == '-')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0 || lossy)
	{
		sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, label, -1);
		g_string_append_printf(out, "%s%.8s", out->len > 0 ? "-" : "theme-", sum);
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * same_name:
 *
 * The files in @user_dir that hold a theme of this name already: called
 * @nick, or whose own name makes the same one (@base; a file put there by
 * hand may be called anything).  @label gets the name of one of them.
 * When @nick is not @base (the name is a shipped theme's, so the import
 * goes to "<base>-imported"), only that file counts: the user's own
 * override of the shipped theme is a different theme and never replaced.
 */
static GPtrArray *
same_name(
	const gchar  *user_dir,
	const gchar  *nick,
	const gchar  *base,
	gchar       **label
){
	g_autoptr(GDir) dir = g_dir_open(user_dir, 0, NULL);
	GPtrArray *found = g_ptr_array_new_with_free_func(g_free);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *path = NULL;
		g_autofree gchar *stem = NULL;
		g_autofree gchar *made = NULL;
		g_autoptr(LatticeTheme) theme = NULL;

		if (name[0] == '.' || (!g_str_has_suffix(name, ".css") && !g_str_has_suffix(name, ".json")))
			continue;
		path = g_build_filename(user_dir, name, NULL);
		stem = g_strndup(name, (gsize)(strrchr(name, '.') - name));
		theme = lattice_theme_new_from_file(path, NULL);
		if (theme != NULL)
			made = nick_from_label(lattice_theme_get_label(theme));
		if (g_strcmp0(stem, nick) != 0 && (strcmp(nick, base) != 0 || g_strcmp0(made, base) != 0))
			continue;
		g_free(*label);
		*label = g_strdup(theme != NULL ? lattice_theme_get_label(theme) : stem);
		g_ptr_array_add(found, g_steal_pointer(&path));
	}
	return found;
}

/* Removes the files a replaced theme leaves behind, never @kept itself
 * (another name for it, on a file system that ignores case). */
static void
remove_replaced(
	GPtrArray   *paths,
	const gchar *kept
){
	GStatBuf now;
	GStatBuf old;
	guint i;

	if (g_stat(kept, &now) != 0)
		return;
	for (i = 0; i < paths->len; i++)
	{
		const gchar *path = g_ptr_array_index(paths, i);

		if (g_strcmp0(path, kept) == 0 || g_lstat(path, &old) != 0 ||
		    (old.st_dev == now.st_dev && old.st_ino == now.st_ino))
			continue;
		if (g_unlink(path) != 0)
			g_warning("Replaced theme %s was not removed: %s", path, g_strerror(errno));
	}
}

/* ── import and removal ──────────────────────────────────────────────── */

/* lattice_theme_import_internal: see lattice-theme-private.h */
gchar *
lattice_theme_import_internal(
	const gchar              *name,
	const gchar              *text,
	gsize                     len,
	const gchar              *user_dir,
	LatticeThemeImportFlags   flags,
	GError                  **error
){
	g_autofree gchar *lower = g_ascii_strdown(name, -1);
	g_autofree gchar *stem = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *nick = NULL;
	g_autofree gchar *file = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *taken = NULL;
	g_autoptr(GPtrArray) replaced = NULL;
	g_autoptr(LatticeTheme) theme = NULL;
	gboolean json = g_str_has_suffix(lower, ".json");
	gboolean styles = FALSE;

	if (!json && !g_str_has_suffix(lower, ".css"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME, "A theme is a .json or a .css file");
		return NULL;
	}
	{
		g_autofree gchar *cut = g_strndup(name, strlen(name) - strlen(json ? ".json" : ".css"));

		stem = lattice_theme_clean_text_internal(cut, LATTICE_THEME_MAX_LABEL);
	}

	/* what it holds */
	theme = lattice_theme_parse_internal(*stem != '\0' ? stem : "Theme", text, json, NULL, error);
	if (theme == NULL || (!json && !lattice_theme_check_css_internal(text, &styles, error)))
		return NULL;
	if (!lattice_theme_has_colors_internal(theme))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_THEME,
		                    "This file sets no theme colours (@define-color name #rrggbb;)");
		return NULL;
	}
	if (styles && (flags & LATTICE_THEME_IMPORT_ALLOW_STYLES) == 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		            "\"%s\" holds more than colours. It can change or hide any part of the window, security "
		            "warnings included. Import it only if you trust where it comes from.",
		            lattice_theme_get_label(theme));
		return NULL;
	}

	/* where it goes: never in the place of a theme lattice comes with, so
	 * no file can pass itself off as "System" */
	base = nick_from_label(lattice_theme_get_label(theme));
	nick = lattice_theme_is_reserved_internal(base) ? g_strconcat(base, "-imported", NULL) : g_strdup(base);
	replaced = same_name(user_dir, nick, base, &taken);
	if (replaced->len > 0 && (flags & LATTICE_THEME_IMPORT_REPLACE) == 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		            "You already have a theme called \"%s\". Replacing it deletes the old one.", taken);
		return NULL;
	}
	file = g_strconcat(nick, theme_extensions[json ? 1 : 0], NULL);
	path = g_build_filename(user_dir, file, NULL);
	if (!lattice_file_write_atomic(path, text, (gssize)len, 0600, error))
		return NULL;
	remove_replaced(replaced, path);
	return g_steal_pointer(&nick);
}

/* lattice_theme_remove_internal: see lattice-theme-private.h */
gboolean
lattice_theme_remove_internal(
	const gchar  *nick,
	const gchar  *user_dir,
	GError      **error
){
	gboolean removed = FALSE;
	guint i;

	/* a theme's name, never a path */
	if (*nick == '\0' || *nick == '.' || strchr(nick, G_DIR_SEPARATOR) != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Not a theme's name");
		return FALSE;
	}
	for (i = 0; i < G_N_ELEMENTS(theme_extensions); i++)
	{
		g_autofree gchar *file = g_strconcat(nick, theme_extensions[i], NULL);
		g_autofree gchar *path = g_build_filename(user_dir, file, NULL);

		/* a link is removed, not what it points to */
		if (g_unlink(path) == 0)
			removed = TRUE;
		else if (errno != ENOENT)
		{
			gint saved = errno;

			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot remove %s: %s", path, g_strerror(saved));
			return FALSE;
		}
	}
	if (!removed)
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no theme file for \"%s\"", nick);
	return removed;
}
