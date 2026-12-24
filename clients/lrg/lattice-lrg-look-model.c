/* lattice-lrg-look-model.c - a theme's colours, as a scene uses them
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Text here lies on a panel through which a moving background shows, so a
 * palette that reads well on a flat window may not.  Every pair that is
 * drawn as text on something is checked with the WCAG contrast ratio and
 * moved until it reaches LATTICE_LRG_CONTRAST: the panel gets more of its
 * own colour, or the text moves towards black or white.  It works for any
 * theme with any scene, the user's own included.
 */

#include "lattice-lrg-models.h"

#include <math.h>

/* WCAG AA for ordinary text */
#define LATTICE_LRG_CONTRAST (4.5)

/* The most of its second or third colour a background shows behind text */
#define EFFECT_SHARE (0.55)

/* Relative luminance (WCAG 2). */
static gdouble
luminance(
	LatticeLrgRgb c
){
	gdouble v[3];
	guint i;

	v[0] = c.r / 255.0;
	v[1] = c.g / 255.0;
	v[2] = c.b / 255.0;
	for (i = 0; i < 3; i++)
		v[i] = v[i] <= 0.04045 ? v[i] / 12.92 : pow((v[i] + 0.055) / 1.055, 2.4);
	return 0.2126 * v[0] + 0.7152 * v[1] + 0.0722 * v[2];
}

/* The contrast ratio of two colours: 1 (none) to 21. */
gdouble
lattice_lrg_contrast(
	LatticeLrgRgb a,
	LatticeLrgRgb b
){
	gdouble x = luminance(a);
	gdouble y = luminance(b);

	return (MAX(x, y) + 0.05) / (MIN(x, y) + 0.05);
}

/* @a with @t (0..1) of @b, as alpha blending mixes them. */
LatticeLrgRgb
lattice_lrg_mix(
	LatticeLrgRgb a,
	LatticeLrgRgb b,
	gdouble       t
){
	LatticeLrgRgb out;

	t = CLAMP(t, 0.0, 1.0);
	out.r = (guint8)lround(a.r + (b.r - a.r) * t);
	out.g = (guint8)lround(a.g + (b.g - a.g) * t);
	out.b = (guint8)lround(a.b + (b.b - a.b) * t);
	return out;
}

/* @text moved towards white or black until it reads on @ground. */
LatticeLrgRgb
lattice_lrg_readable(
	LatticeLrgRgb text,
	LatticeLrgRgb ground,
	gdouble       ratio
){
	const LatticeLrgRgb white = { 255, 255, 255 };
	const LatticeLrgRgb black = { 0, 0, 0 };
	LatticeLrgRgb pole = lattice_lrg_contrast(white, ground) >= lattice_lrg_contrast(black, ground) ? white : black;
	guint i;

	for (i = 0; i <= 20; i++)
	{
		LatticeLrgRgb c = lattice_lrg_mix(text, pole, i / 20.0);

		if (lattice_lrg_contrast(c, ground) >= ratio)
			return c;
	}
	return pole;
}

/*
 * How much of its own colour a panel needs, at least @wanted, for @text to
 * read even where @worst shows through.
 */
gdouble
lattice_lrg_panel_opacity(
	LatticeLrgRgb text,
	LatticeLrgRgb panel,
	LatticeLrgRgb worst,
	gdouble       wanted,
	gdouble       ratio
){
	gdouble a;

	for (a = CLAMP(wanted, 0.0, 1.0); a < 1.0; a += 0.02)
		if (lattice_lrg_contrast(text, lattice_lrg_mix(worst, panel, a)) >= ratio)
			return a;
	return 1.0;
}

/* A theme's colour, or @fallback: a partial theme is a valid theme. */
LatticeLrgRgb
lattice_lrg_theme_rgb(
	LatticeTheme  *theme,
	const gchar   *name,
	LatticeLrgRgb  fallback
){
	LatticeLrgRgb c;

	return lattice_theme_get_rgb(theme, name, &c.r, &c.g, &c.b) ? c : fallback;
}

static LatticeLrgRgb
scene_rgb(
	LatticeScene *scene,
	const gchar  *key,
	LatticeTheme *theme
){
	LatticeLrgRgb c;

	(void)lattice_scene_get_rgb(scene, key, theme, &c.r, &c.g, &c.b);
	return c;
}

/* Everything drawn takes its colours from here. */
void
lattice_lrg_palette_init(
	LatticeLrgPalette *self,
	LatticeTheme      *theme,
	LatticeScene      *scene
){
	const LatticeLrgRgb night = { 30, 30, 46 };
	const LatticeLrgRgb day = { 205, 214, 244 };
	LatticeLrgRgb worst;
	LatticeLrgRgb seen;
	gdouble farthest = 0.0;
	guint i;

	self->window = lattice_lrg_theme_rgb(theme, "window_bg_color", night);
	self->panel = lattice_lrg_theme_rgb(theme, "view_bg_color", self->window);
	self->text = lattice_lrg_theme_rgb(theme, "view_fg_color", lattice_lrg_theme_rgb(theme, "window_fg_color", day));
	self->dark = luminance(self->panel) < 0.35;
	self->background[0] = scene_rgb(scene, "background.color1", theme);
	self->background[1] = scene_rgb(scene, "background.color2", theme);
	self->background[2] = scene_rgb(scene, "background.color3", theme);

	/* the background colour furthest from the panel is what shows through
	 * at its worst; the effects lay their light over the ground, and under
	 * a panel's blur no place keeps more than this much of it */
	self->text = lattice_lrg_readable(self->text, self->panel, 7.0);
	worst = self->background[0];
	for (i = 0; i < 3; i++)
	{
		LatticeLrgRgb c = lattice_lrg_mix(self->background[0], self->background[i], EFFECT_SHARE);
		gdouble d = lattice_lrg_contrast(c, self->panel);

		if (d > farthest)
		{
			farthest = d;
			worst = c;
		}
	}
	self->panel_opacity = lattice_lrg_panel_opacity(self->text, self->panel, worst,
	                                                lattice_scene_get_number(scene, "panel.opacity"),
	                                                LATTICE_LRG_CONTRAST + 0.2);
	seen = lattice_lrg_mix(worst, self->panel, self->panel_opacity);

	self->dim = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "lattice_dim_fg",
	                                                       lattice_lrg_mix(self->text, self->panel, 0.4)),
	                                 seen, LATTICE_LRG_CONTRAST);
	self->accent = scene_rgb(scene, "accent.color", theme);
	self->on_accent = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "accent_fg_color", self->text), self->accent,
	                                       LATTICE_LRG_CONTRAST);
	self->highlight = lattice_lrg_readable(self->accent, seen, LATTICE_LRG_CONTRAST);
	self->link = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "lattice_link", self->accent), seen,
	                                  LATTICE_LRG_CONTRAST);
	self->bubble = lattice_lrg_theme_rgb(theme, "lattice_bubble_other_bg", lattice_lrg_mix(self->panel, self->text, 0.1));
	self->bubble_text = lattice_lrg_readable(self->text, self->bubble, LATTICE_LRG_CONTRAST + 0.5);
	self->success = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "success_color", self->accent), seen,
	                                     LATTICE_LRG_CONTRAST);
	self->warning = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "warning_color", self->accent), seen,
	                                     LATTICE_LRG_CONTRAST);
	self->error = lattice_lrg_readable(lattice_lrg_theme_rgb(theme, "error_color", self->accent), seen,
	                                   LATTICE_LRG_CONTRAST);
}

/* A sender's own colour: the same everywhere, and always readable. */
LatticeLrgRgb
lattice_lrg_sender_color(
	const LatticeLrgPalette *palette,
	const gchar             *user_id
){
	const LatticeLrgRgb hues[] = {
		{ 243, 139, 168 }, { 250, 179, 135 }, { 249, 226, 175 }, { 166, 227, 161 },
		{ 148, 226, 213 }, { 137, 180, 250 }, { 180, 190, 254 }, { 203, 166, 247 }
	};
	LatticeLrgRgb c = hues[lattice_text_sender_hue(user_id) % G_N_ELEMENTS(hues)];

	return lattice_lrg_readable(c, palette->panel, LATTICE_LRG_CONTRAST);
}

/* The settings, as what the drawing asks: lrg.* and ui.animations. */
void
lattice_lrg_effects_init(
	LatticeLrgEffects *self,
	LatticeConfig     *config
){
	g_autofree gchar *level = lattice_config_get_string(config, "lrg.effects");
	gboolean animations = lattice_config_get_boolean(config, "ui.animations");
	gboolean subtle = g_strcmp0(level, "subtle") == 0;
	gboolean full = g_strcmp0(level, "full") == 0;
	gboolean off = g_strcmp0(level, "off") == 0;

	self->animations = animations && !off;
	self->moving = animations && !off && !subtle;
	self->glass = !off && lattice_config_get_boolean(config, "lrg.glass");
	self->bloom = !off && !subtle && lattice_config_get_boolean(config, "lrg.bloom");
	self->particles = !self->moving || !lattice_config_get_boolean(config, "lrg.particles") ? 0.0 : full ? 1.0 : 0.6;
	self->fps = full ? 0.0 : (gdouble)lattice_config_get_int(config, "lrg.background_fps");
}
