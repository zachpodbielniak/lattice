/* lattice-theme.h - colour themes shared by every backend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_THEME_H
#define LATTICE_THEME_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_THEME (lattice_theme_get_type ())

G_DECLARE_FINAL_TYPE(LatticeTheme, lattice_theme, LATTICE, THEME, GObject)

/**
 * LatticeThemeVariant:
 * @LATTICE_THEME_VARIANT_SYSTEM: follow the desktop's light/dark preference
 * @LATTICE_THEME_VARIANT_LIGHT: a light palette
 * @LATTICE_THEME_VARIANT_DARK: a dark palette
 *
 * Whether a theme is light, dark, or follows the desktop.
 */
typedef enum
{
	LATTICE_THEME_VARIANT_SYSTEM,
	LATTICE_THEME_VARIANT_LIGHT,
	LATTICE_THEME_VARIANT_DARK
} LatticeThemeVariant;

GType
lattice_theme_variant_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_THEME_VARIANT (lattice_theme_variant_get_type ())

/**
 * LatticeThemeImportFlags:
 * @LATTICE_THEME_IMPORT_NONE: nothing was confirmed yet
 * @LATTICE_THEME_IMPORT_ALLOW_STYLES: the user agreed to a CSS theme that
 *   holds more than colours
 * @LATTICE_THEME_IMPORT_REPLACE: the user agreed to replace their theme of
 *   the same name
 *
 * What the user has agreed to, for lattice_app_import_theme_async().  Set
 * one only after asking.
 */
typedef enum
{
	LATTICE_THEME_IMPORT_NONE         = 0,
	LATTICE_THEME_IMPORT_ALLOW_STYLES = 1 << 0,
	LATTICE_THEME_IMPORT_REPLACE      = 1 << 1
} LatticeThemeImportFlags;

GType
lattice_theme_import_flags_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_THEME_IMPORT_FLAGS (lattice_theme_import_flags_get_type ())

LatticeTheme *
lattice_theme_new_from_css(
	const gchar          *nick,
	const gchar          *label,
	LatticeThemeVariant   variant,
	const gchar          *css
);

LatticeTheme *
lattice_theme_new_from_file(
	const gchar  *path,
	GError      **error
);

GListModel *
lattice_theme_list(
	const gchar *user_dir
);

LatticeTheme *
lattice_theme_lookup(
	const gchar *nick,
	const gchar *user_dir
);

gchar *
lattice_theme_get_user_dir(void);

const gchar *
lattice_theme_get_nick(
	LatticeTheme *self
);

const gchar *
lattice_theme_get_label(
	LatticeTheme *self
);

LatticeThemeVariant
lattice_theme_get_variant(
	LatticeTheme *self
);

gboolean
lattice_theme_is_user_theme(
	LatticeTheme *self
);

const gchar *
lattice_theme_get_css(
	LatticeTheme *self
);

const gchar *
lattice_theme_get_color(
	LatticeTheme *self,
	const gchar  *name
);

gchar *
lattice_theme_get_code_color(
	LatticeTheme *self,
	guint         token
);

gchar **
lattice_theme_get_code_colors(
	LatticeTheme *self
);

gboolean
lattice_theme_get_rgb(
	LatticeTheme *self,
	const gchar  *name,
	guint8       *red,
	guint8       *green,
	guint8       *blue
);

gchar **
lattice_theme_get_missing_colors(
	LatticeTheme *self
);

const gchar *
lattice_theme_get_structure_css(void);

const gchar * const *
lattice_theme_get_required_colors(void);

gchar **
lattice_theme_get_shipped_dirs(void);

gboolean
lattice_theme_split_font(
	const gchar  *font,
	gchar       **family,
	gdouble      *size
);

gchar *
lattice_theme_get_font_css(
	const gchar *font,
	const gchar *monospace_font
);

gchar *
lattice_theme_get_web_css(
	LatticeTheme *self,
	const gchar  *font,
	const gchar  *monospace_font
);

G_END_DECLS

#endif /* LATTICE_THEME_H */
