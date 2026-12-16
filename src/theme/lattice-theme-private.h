/* lattice-theme-private.h - reading, checking and storing theme files
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here reads or writes the disk or works on a whole file: it
 * runs on a worker thread (LatticeApp's import, removal and rescan), or
 * before the main loop does.
 */

#ifndef LATTICE_THEME_PRIVATE_H
#define LATTICE_THEME_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-theme-private.h is internal to liblattice."
#endif

#include "lattice.h"

G_BEGIN_DECLS

/* the most a theme file may hold, whatever its kind and way in */
#define LATTICE_THEME_MAX_FILE_SIZE (256 * 1024)

/* the longest label, in characters */
#define LATTICE_THEME_MAX_LABEL (64)

/*
 * The text of a theme file: a regular file, at most
 * LATTICE_THEME_MAX_FILE_SIZE (never more is read), UTF-8, no NUL.
 */
G_GNUC_INTERNAL gchar *
lattice_theme_read_internal(
	GFile         *file,
	gsize         *len,
	GCancellable  *cancellable,
	GError       **error
);

/*
 * The theme in @text, JSON or CSS.  @ignored (optional) gets the names of
 * a JSON theme's unknown keys as one clean line, or NULL.
 */
G_GNUC_INTERNAL LatticeTheme *
lattice_theme_parse_internal(
	const gchar  *nick,
	const gchar  *text,
	gboolean      json,
	gchar       **ignored,
	GError      **error
);

/* lattice-theme-json.c: the JSON half of lattice_theme_parse_internal() */
G_GNUC_INTERNAL LatticeTheme *
lattice_theme_parse_json_internal(
	const gchar  *nick,
	const gchar  *text,
	gchar       **ignored,
	GError      **error
);

/* @text as one line of at most @max characters, without control or bidi
 * override characters: names from a file are shown, logged and printed. */
G_GNUC_INTERNAL gchar *
lattice_theme_clean_text_internal(
	const gchar *text,
	guint        max
);

/* lowercase "#rrggbb" for "#rgb" or "#rrggbb", NULL for anything else */
G_GNUC_INTERNAL gchar *
lattice_theme_normalize_hex_internal(
	const gchar *text
);

/* Whether @nick is a built-in theme's, or a shipped one's (reads the disk). */
G_GNUC_INTERNAL gboolean
lattice_theme_is_reserved_internal(
	const gchar *nick
);

/*
 * Whether the CSS of a theme may go to GTK.  FALSE with @error set when it
 * could load a file (@import, url()) or is broken in a way that leaves a
 * doubt about it; else @styles says whether it holds anything that is not
 * plainly a comment or a colour.  The same for an import and for a file
 * put in the theme folder by hand.
 */
G_GNUC_INTERNAL gboolean
lattice_theme_check_css_internal(
	const gchar  *css,
	gboolean     *styles,
	GError      **error
);

/* Whether @self sets any colour lattice can read. */
G_GNUC_INTERNAL gboolean
lattice_theme_has_colors_internal(
	LatticeTheme *self
);

/*
 * Checks @text (from a file called @name) and writes it to @user_dir
 * under a name made from the theme's own: see
 * lattice_app_import_theme_async().  Returns the new theme's nick.
 */
G_GNUC_INTERNAL gchar *
lattice_theme_import_internal(
	const gchar              *name,
	const gchar              *text,
	gsize                     len,
	const gchar              *user_dir,
	LatticeThemeImportFlags   flags,
	GError                  **error
);

/* Deletes @nick's files from @user_dir: see lattice_app_remove_theme_async(). */
G_GNUC_INTERNAL gboolean
lattice_theme_remove_internal(
	const gchar  *nick,
	const gchar  *user_dir,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_THEME_PRIVATE_H */
