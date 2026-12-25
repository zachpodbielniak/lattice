/* lattice-lrg-scene.c - the look: theme and scene put to work
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A frame has two parts.  The scene comes first: the background effect and
 * the particles, captured on their own so that only they bloom.  Then the
 * canvas draws the interface over it, its glass panels bending and blurring
 * what the scene left on the screen.  Text is therefore never bloomed or
 * blurred, whatever a scene asks for.
 *
 * Bursts belong to the scene part too, but they are drawn over the panels
 * (lattice_lrg_paint_bursts, called by the shell), so a comet leaving the
 * composer is seen.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <rlgl.h>
#include <string.h>

static const gchar *const burst_names[LRG_N_BURSTS] = { "ambient", "send", "receive", "react", "mention" };

GrlColor
lattice_lrg_color(
	LatticeLrgRgb c,
	gdouble       alpha
){
	GrlColor out;

	out.r = c.r;
	out.g = c.g;
	out.b = c.b;
	out.a = (guint8)(CLAMP(alpha, 0.0, 1.0) * 255.0 + 0.5);
	return out;
}

/* ── fonts ────────────────────────────────────────────────────────────── */

/* The family of a Pango description: "Inter Bold 11" is "Inter". */
static gchar *
font_family(
	LatticeLrgBackend *self,
	const gchar       *option
){
	static const gchar *styles[] = { "bold", "regular", "medium", "light", "italic", "semi-bold", "semibold" };
	g_autofree gchar *text = lattice_config_get_string(self->config, option);
	g_auto(GStrv) words = NULL;
	guint n;
	guint i;

	if (text == NULL || *g_strstrip(text) == '\0')
		return NULL;
	words = g_strsplit(text, " ", -1);
	for (n = g_strv_length(words); n > 1; n--)
	{
		gboolean drop = g_ascii_isdigit(words[n - 1][0]) || words[n - 1][0] == '\0';

		for (i = 0; i < G_N_ELEMENTS(styles); i++)
			drop |= g_ascii_strcasecmp(words[n - 1], styles[i]) == 0;
		if (!drop)
			break;
		g_clear_pointer(&words[n - 1], g_free);
	}
	return g_strjoinv(" ", words);
}

/* The first of @families there is, with fallbacks for other scripts. */
static LrgPaintFont *
find_face(
	const gchar        *wanted,
	const gchar *const *families
){
	LrgPaintFont *font = wanted != NULL ? lrg_paint_font_new_for_family(wanted, NULL) : NULL;
	guint i;

	for (i = 0; font == NULL && families[i] != NULL; i++)
		font = lrg_paint_font_new_for_family(families[i], NULL);
	if (font != NULL)
		lrg_paint_font_add_system_fallbacks(font);
	return font;
}

static void
load_fonts(
	LatticeLrgBackend *self
){
	static const gchar *const sans[] = { "Inter", "Adwaita Sans", "Cantarell", "Noto Sans", "sans-serif", NULL };
	static const gchar *const mono[] = { "JetBrains Mono", "Adwaita Mono", "Noto Sans Mono", "monospace", NULL };
	g_autofree gchar *family = font_family(self, "ui.font");
	g_autofree gchar *mono_family = font_family(self, "ui.monospace_font");
	gchar *names = g_strdup_printf("%s\n%s", family != NULL ? family : "", mono_family != NULL ? mono_family : "");
	guint i;

	if (g_strcmp0(names, self->font_names) == 0)
	{
		g_free(names);
		return;
	}

	/* looking them up reads the disk: only when the names are others */
	g_free(self->font_names);
	self->font_names = names;
	for (i = 0; i < LRG_N_FACES; i++)
		g_clear_object(&self->faces[i]);
	self->faces[LRG_FACE_REGULAR] = find_face(family, sans);
	if (self->faces[LRG_FACE_REGULAR] == NULL)
		self->faces[LRG_FACE_REGULAR] = lrg_paint_font_get_system_default() != NULL
		                                ? g_object_ref(lrg_paint_font_get_system_default()) : NULL;
	self->faces[LRG_FACE_MONO] = find_face(mono_family, mono);

	/* A real bold face, unless the font has none of its own: a variable
	 * font answers with the same file, and is thickened instead */
	for (i = 0; self->faces[LRG_FACE_BOLD] == NULL && (family != NULL ? i < 1 : sans[i] != NULL); i++)
	{
		g_autofree gchar *name = g_strconcat(family != NULL ? family : sans[i], ":bold", NULL);
		g_autoptr(LrgPaintFont) bold = lrg_paint_font_new_for_family(name, NULL);

		if (bold == NULL)
			continue;
		if (g_strcmp0(lrg_paint_font_get_path(bold), self->faces[LRG_FACE_REGULAR] != NULL
		              ? lrg_paint_font_get_path(self->faces[LRG_FACE_REGULAR]) : NULL) != 0)
		{
			lrg_paint_font_add_system_fallbacks(bold);
			self->faces[LRG_FACE_BOLD] = g_steal_pointer(&bold);
		}
		break;
	}
	g_hash_table_remove_all(self->labels);
	if (self->faces[LRG_FACE_REGULAR] != NULL)
		lrg_paint_font_set_default(self->faces[LRG_FACE_REGULAR]);
}

/* ── the theme for libregnum's own widgets ────────────────────────────── */

static void
role(
	LatticeLrgBackend *self,
	LrgThemeColor      which,
	LatticeLrgRgb      color,
	gdouble            alpha
){
	GrlColor c = lattice_lrg_color(color, alpha);

	lrg_theme_set_color(self->theme, which, &c);
}

static void
apply_theme(
	LatticeLrgBackend *self
){
	const LatticeLrgPalette *p = &self->palette;
	LatticeLrgRgb control = lattice_lrg_mix(p->panel, p->text, 0.12);
	gfloat radius = (gfloat)lattice_scene_get_number(self->scene, "accent.radius");

	if (self->theme == NULL)
		self->theme = lrg_theme_new();
	role(self, LRG_THEME_COLOR_WINDOW, p->window, 1.0);
	role(self, LRG_THEME_COLOR_PANEL, p->panel, 1.0);
	role(self, LRG_THEME_COLOR_SURFACE, p->panel, 1.0);
	role(self, LRG_THEME_COLOR_BORDER, p->highlight, 0.30);
	role(self, LRG_THEME_COLOR_TEXT, p->text, 1.0);
	role(self, LRG_THEME_COLOR_TEXT_MUTED, p->dim, 1.0);
	role(self, LRG_THEME_COLOR_TEXT_ON_ACCENT, p->on_accent, 1.0);
	role(self, LRG_THEME_COLOR_ACCENT, p->highlight, 1.0);
	role(self, LRG_THEME_COLOR_ACCENT_HOVER, lattice_lrg_mix(p->highlight, p->text, 0.15), 1.0);
	role(self, LRG_THEME_COLOR_ACCENT_PRESSED, lattice_lrg_mix(p->highlight, p->panel, 0.15), 1.0);
	role(self, LRG_THEME_COLOR_CONTROL, control, 0.8);
	role(self, LRG_THEME_COLOR_CONTROL_HOVER, lattice_lrg_mix(control, p->text, 0.10), 0.9);
	role(self, LRG_THEME_COLOR_CONTROL_PRESSED, lattice_lrg_mix(control, p->panel, 0.30), 0.9);
	role(self, LRG_THEME_COLOR_INPUT, p->panel, 0.55);
	role(self, LRG_THEME_COLOR_FOCUS, p->highlight, 1.0);
	role(self, LRG_THEME_COLOR_SELECTION, p->accent, 0.45);
	role(self, LRG_THEME_COLOR_TRACK, control, 0.5);
	role(self, LRG_THEME_COLOR_HANDLE, lattice_lrg_mix(p->panel, p->text, 0.45), 0.8);
	role(self, LRG_THEME_COLOR_LINK, p->link, 1.0);
	role(self, LRG_THEME_COLOR_SUCCESS, p->success, 1.0);
	role(self, LRG_THEME_COLOR_WARNING, p->warning, 1.0);
	role(self, LRG_THEME_COLOR_DANGER, p->error, 1.0);
	lrg_theme_set_metric(self->theme, LRG_THEME_METRIC_CORNER_RADIUS, radius);
	lrg_theme_set_metric(self->theme, LRG_THEME_METRIC_FONT_SIZE, 14.0f);
	lrg_theme_set_metric(self->theme, LRG_THEME_METRIC_CONTROL_HEIGHT, 38.0f);
	lrg_theme_set_motion(self->theme, !self->effects.animations ? LRG_MOTION_NONE
	                     : lattice_scene_get_number(self->scene, "motion.damping") < 0.75 ? LRG_MOTION_BOUNCY
	                     : lattice_scene_get_number(self->scene, "motion.response") < 0.22 ? LRG_MOTION_SNAPPY
	                     : LRG_MOTION_SMOOTH);
	lrg_theme_set_paint_font(self->theme, self->faces[LRG_FACE_REGULAR]);
	if (self->canvas != NULL)
		lrg_widget_set_theme(LRG_WIDGET(self->canvas), self->theme);
	lrg_motion_set_reduced(!self->effects.animations);
}

/* ── background and particles ─────────────────────────────────────────── */

/* The background when a scene's own cannot be drawn */
#define FALLBACK_EFFECT "nebula"

/* The one effect that is a file's: its source is replaced, never added to,
 * so editing a shader for an hour uses up nothing */
#define OWN_EFFECT "lattice-own"

/* The id of one of lattice's backgrounds, or of one of libregnum's. */
static gint
named_effect(
	const gchar *name
){
	const gchar *source = lattice_lrg_shader(name);
	g_autofree gchar *key = NULL;
	gint id;

	if (g_strcmp0(name, "none") == 0)
		return LRG_PAINT_EFFECT_NONE;
	if (source == NULL)
		return lrg_paint_effect_lookup(name);
	key = g_strconcat("lattice-", name, NULL);
	id = lrg_paint_effect_lookup(key);
	return id > 0 ? id : lrg_paint_effect_register(key, source, NULL);
}

/*
 * effect_for:
 *
 * The id of the scene's background.  A shader out of a file is compiled by
 * itself first: libregnum makes one program of all of them, and a mistake
 * in one would leave every background blank.  One that is refused gives way
 * to the default scene's.
 */
static gint
effect_for(
	LatticeLrgBackend *self
){
	const gchar *source = lattice_scene_get_shader(self->scene, "background.effect");
	g_autoptr(GError) error = NULL;
	gint own = lrg_paint_effect_lookup(OWN_EFFECT);

	if (source == NULL)
		return named_effect(lattice_scene_get_text(self->scene, "background.effect"));
	if (!self->has_window || lrg_paint_renderer_check_effect(self->scene_renderer, source, own, &error))
	{
		if (own < 0)
			own = lrg_paint_effect_register(OWN_EFFECT, source, &error);
		else if (!lrg_paint_effect_update(own, source, &error))
			own = -1;
		if (own > 0)
			return own;
	}
	g_warning("scene %s: %s", lattice_scene_get_nick(self->scene), error->message);
	lattice_lrg_set_status(self, "This scene's shader has a mistake; it is in the log. Showing the nebula instead");
	return named_effect(FALLBACK_EFFECT);
}

static gdouble
burst_number(
	LatticeLrgBackend *self,
	LrgBurst           burst,
	const gchar       *key
){
	g_autofree gchar *full = g_strconcat(burst_names[burst], ".", key, NULL);

	return lattice_scene_get_number(self->scene, full);
}

/* Sets the emitters up for the scene's five kinds of particles. */
static void
setup_particles(
	LatticeLrgBackend *self
){
	guint i;

	for (i = 0; i < LRG_N_BURSTS; i++)
	{
		g_autofree gchar *color_key = g_strconcat(burst_names[i], ".color", NULL);
		gdouble size = burst_number(self, i, "size");
		gdouble speed = burst_number(self, i, "speed");
		gdouble life = burst_number(self, i, "life");
		gdouble angle = burst_number(self, i, "direction") * G_PI / 180.0;
		LatticeLrgRgb c;
		LrgParticleEmitter *e;

		if (self->particles[i] == NULL)
		{
			self->particles[i] = lrg_particle_system_new(400);
			self->emitters[i] = lrg_particle_emitter_new();
			lrg_particle_system_add_emitter(self->particles[i], self->emitters[i]);
		}
		e = self->emitters[i];
		(void)lattice_scene_get_rgb(self->scene, color_key, lattice_app_get_theme(self->app), &c.r, &c.g, &c.b);
		lrg_particle_emitter_set_emission_shape(e, LRG_EMISSION_SHAPE_CONE);
		lrg_particle_emitter_set_emission_rate(e, 0.0f);
		lrg_particle_emitter_set_direction(e, (gfloat)cos(angle), (gfloat)sin(angle), 0.0f);
		lrg_particle_emitter_set_spread_angle(e, (gfloat)(burst_number(self, i, "spread") * G_PI / 360.0));
		lrg_particle_emitter_set_initial_size(e, (gfloat)(size / 3.0), (gfloat)size);
		lrg_particle_emitter_set_initial_speed(e, (gfloat)(speed * 0.25), (gfloat)speed);
		lrg_particle_emitter_set_initial_lifetime(e, (gfloat)(life * 0.5), (gfloat)life);
		lrg_particle_emitter_set_start_color(e, c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 1.0f);
		lrg_particle_emitter_set_end_color(e, c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, 0.0f);
		lrg_particle_system_clear_forces(self->particles[i]);
		g_clear_object(&self->gravity[i]);
		self->gravity[i] = lrg_particle_force_gravity_new(0.0f, (gfloat)burst_number(self, i, "gravity"), 0.0f);
		lrg_particle_system_add_force(self->particles[i], self->gravity[i]);
		lrg_particle_system_play(self->particles[i]);
		if (i == LRG_BURST_AMBIENT || self->effects.particles <= 0.0)
			lrg_particle_system_clear(self->particles[i]);
	}
}

static LrgParticleGlyph
glyph_for(
	LatticeLrgBackend *self,
	LrgBurst           burst,
	gboolean          *none
){
	static const struct { const gchar *name; LrgParticleGlyph glyph; } all[] = {
		{ "dot", LRG_PARTICLE_GLYPH_DOT }, { "glow", LRG_PARTICLE_GLYPH_GLOW }, { "ring", LRG_PARTICLE_GLYPH_RING },
		{ "streak", LRG_PARTICLE_GLYPH_STREAK }, { "spark", LRG_PARTICLE_GLYPH_SPARK },
		{ "shard", LRG_PARTICLE_GLYPH_SHARD }
	};
	g_autofree gchar *key = g_strconcat(burst_names[burst], ".glyph", NULL);
	const gchar *name = lattice_scene_get_text(self->scene, key);
	guint i;

	*none = TRUE;
	for (i = 0; i < G_N_ELEMENTS(all); i++)
		if (g_strcmp0(all[i].name, name) == 0)
		{
			*none = FALSE;
			return all[i].glyph;
		}
	return LRG_PARTICLE_GLYPH_DOT;
}

/*
 * lattice_lrg_burst:
 *
 * Particles for something that happened at @x, @y.  Nothing while locked:
 * a burst would say that a message came.
 */
void
lattice_lrg_burst(
	LatticeLrgBackend *self,
	LrgBurst           burst,
	gfloat             x,
	gfloat             y
){
	guint count = (guint)lround(burst_number(self, burst, "count") * self->effects.particles);

	if (count == 0 || lattice_lrg_is_locked(self))
		return;
	lrg_particle_system_emit_at(self->particles[burst], x, y, 0.0f, count);
	lattice_lrg_wake(self);
}

/* Advances the particles; returns whether any burst is still flying. */
gboolean
lattice_lrg_scene_step(
	LatticeLrgBackend *self,
	gfloat             delta
){
	gboolean busy = FALSE;
	guint want;
	guint i;

	if (self->effects.particles <= 0.0)
		return FALSE;
	for (i = 0; i < LRG_N_BURSTS; i++)
	{
		if (lrg_particle_system_get_active_count(self->particles[i]) == 0 && i != LRG_BURST_AMBIENT)
			continue;
		lrg_particle_system_update(self->particles[i], delta);
		busy |= i != LRG_BURST_AMBIENT && lrg_particle_system_get_active_count(self->particles[i]) > 0;
	}

	/* the drifting ones are replaced as they go, anywhere in the window */
	want = (guint)lround(burst_number(self, LRG_BURST_AMBIENT, "count") * self->effects.particles);
	while (lrg_particle_system_get_active_count(self->particles[LRG_BURST_AMBIENT]) < want)
	{
		gfloat x = (gfloat)g_random_double_range(0.0, MAX(1, self->width));
		gfloat y = (gfloat)g_random_double_range(0.0, MAX(1, self->height));

		if (lrg_particle_system_emit_at(self->particles[LRG_BURST_AMBIENT], x, y, 0.0f, 1) == 0)
			break;
	}
	return busy;
}

static void
paint_particles(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	LrgBurst           burst
){
	gboolean none;
	LrgParticleGlyph glyph = glyph_for(self, burst, &none);

	if (!none && lrg_particle_system_get_active_count(self->particles[burst]) > 0)
		lrg_particle_system_paint(self->particles[burst], list, glyph);
}

/*
 * record_scene:
 *
 * The background over the whole window, a little larger when it follows
 * the pointer, and the drifting particles.
 */
static void
record_scene(
	LatticeLrgBackend *self
){
	const LatticeLrgPalette *p = &self->palette;
	gfloat parallax = self->effects.moving ? (gfloat)lattice_scene_get_number(self->scene, "motion.parallax") : 0.0f;
	gfloat w = (gfloat)self->width;
	gfloat h = (gfloat)self->height;
	gfloat dx = 0.0f;
	gfloat dy = 0.0f;
	gdouble dim = lattice_scene_get_number(self->scene, "background.dim");
	GrlColor ground = lattice_lrg_color(p->window, 1.0);
	LrgPaintEffectParams params;
	LrgCornerRadii radii;

	lrg_paint_list_clear(self->scene_list);
	lrg_paint_list_rect(self->scene_list, 0.0f, 0.0f, w, h, 0.0f, &ground);
	if (parallax > 0.0f && w > 0.0f && h > 0.0f)
	{
		dx = (self->pointer_x / w - 0.5f) * -parallax;
		dy = (self->pointer_y / h - 0.5f) * -parallax;
	}
	if (self->background != LRG_PAINT_EFFECT_NONE)
	{
		lrg_paint_effect_params_init_default(&params);
		params.color1 = lattice_lrg_color(p->background[0], 1.0);
		params.color2 = lattice_lrg_color(p->background[1], 1.0);
		params.color3 = lattice_lrg_color(p->background[2], 1.0);
		params.intensity = (gfloat)lattice_scene_get_number(self->scene, "background.intensity");
		params.speed = self->effects.moving ? (gfloat)lattice_scene_get_number(self->scene, "background.speed") : 0.0f;
		params.scale = (gfloat)lattice_scene_get_number(self->scene, "background.scale");
		lrg_corner_radii_init_uniform(&radii, 0.0f);

		/* a still background shows a moment worth looking at, not time 0 */
		lrg_paint_list_set_time(self->scene_list, 20.0 + (self->effects.moving ? self->clock : 0.0));
		if (!self->effects.moving)
			params.speed = 1.0f;
		lrg_paint_list_effect(self->scene_list, dx - parallax, dy - parallax, w + parallax * 2.0f,
		                      h + parallax * 2.0f, &radii, self->background, &params);
	}
	if (dim > 0.0)
	{
		GrlColor veil = lattice_lrg_color(p->window, dim);

		lrg_paint_list_rect(self->scene_list, 0.0f, 0.0f, w, h, 0.0f, &veil);
	}
	if (self->effects.particles > 0.0)
		paint_particles(self, self->scene_list, LRG_BURST_AMBIENT);
}

/*
 * lattice_lrg_scene_render:
 *
 * Draws the scene into the window, blooming when it should.  Call it with
 * no matrix pushed: binding a render target, or the window again, makes
 * raylib forget that one is, and the pop after it then leaves the scale in
 * place.  Every frame would be ui.zoom times larger than the one before.
 */
void
lattice_lrg_scene_render(
	LatticeLrgBackend *self,
	gfloat             delta
){
	gboolean bloom = self->effects.bloom && lattice_scene_get_number(self->scene, "bloom.intensity") > 0.0;

	record_scene(self);
	if (!bloom)
	{
		rlPushMatrix();
		rlScalef(self->scale, self->scale, 1.0f);
		lrg_paint_renderer_render(self->scene_renderer, self->scene_list);
		rlDrawRenderBatchActive();
		rlPopMatrix();
		return;
	}
	if (self->post == NULL)
	{
		self->post = lrg_post_processor_new((guint)MAX(1, GetRenderWidth()), (guint)MAX(1, GetRenderHeight()));
		self->bloom = lrg_bloom_new();
		lrg_post_processor_set_auto_resize(self->post, TRUE);
		lrg_post_processor_add_effect(self->post, LRG_POST_EFFECT(self->bloom));
	}
	lrg_bloom_set_threshold(self->bloom, (gfloat)lattice_scene_get_number(self->scene, "bloom.threshold"));
	lrg_bloom_set_intensity(self->bloom, (gfloat)lattice_scene_get_number(self->scene, "bloom.intensity"));
	lrg_post_processor_begin_capture(self->post);

	/* the capture is in pixels; the scene is in the window's units */
	rlPushMatrix();
	rlScalef(GetRenderWidth() / (gfloat)MAX(1, self->width), GetRenderHeight() / (gfloat)MAX(1, self->height), 1.0f);
	lrg_paint_renderer_render(self->scene_renderer, self->scene_list);
	rlDrawRenderBatchActive();
	rlPopMatrix();
	lrg_post_processor_end_capture(self->post);
	lrg_post_processor_render(self->post, delta);
}

/* ── panels ───────────────────────────────────────────────────────────── */

/* Bright brackets at the four corners. */
static void
paint_brackets(
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          w,
	gfloat          h,
	gfloat          len,
	const GrlColor *color
){
	const gfloat t = 2.0f;
	guint i;

	len = MIN(len, MIN(w, h) * 0.4f);
	for (i = 0; i < 4; i++)
	{
		gfloat cx = (i & 1) ? x + w : x;
		gfloat cy = (i & 2) ? y + h : y;

		lrg_paint_list_rect(list, (i & 1) ? cx - len : cx, (i & 2) ? cy - t : cy, len, t, 0.0f, color);
		lrg_paint_list_rect(list, (i & 1) ? cx - t : cx, (i & 2) ? cy - len : cy, t, len, 0.0f, color);
	}
}

/* What everything is written on, made of what the scene says. */
void
lattice_lrg_paint_panel(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
){
	const LatticeLrgPalette *p = &self->palette;
	LatticeScene *s = self->scene;
	const gchar *material = lattice_scene_get_text(s, "panel.material");
	gfloat radius = MIN(self->look_radius, MIN(width, height) * 0.5f);
	gfloat glow = (gfloat)lattice_scene_get_number(s, "panel.glow");
	gfloat border = (gfloat)lattice_scene_get_number(s, "panel.border-width");
	gfloat brackets = (gfloat)lattice_scene_get_number(s, "panel.brackets");
	GrlColor tint = lattice_lrg_color(p->panel, p->panel_opacity);
	LatticeLrgRgb line;

	(void)lattice_scene_get_rgb(s, "panel.border", lattice_app_get_theme(self->app), &line.r, &line.g, &line.b);
	if (glow > 0.0f && self->effects.glass)
	{
		GrlColor c = lattice_lrg_color(line, 0.22);

		lrg_paint_list_shadow(list, x, y, width, height, radius, glow, 0.0f, 0.0f, 0.0f, &c);
	}
	else if (self->effects.glass)
	{
		const LatticeLrgRgb black = { 0, 0, 0 };
		GrlColor c = lattice_lrg_color(black, p->dark ? 0.35 : 0.14);

		lrg_paint_list_shadow(list, x, y, width, height, radius, 22.0f, 0.0f, 0.0f, 6.0f, &c);
	}
	if (self->effects.glass && g_strcmp0(material, "glass") == 0)
	{
		LrgPaintGlass glass;
		LrgCornerRadii radii;

		lrg_corner_radii_init_uniform(&radii, radius);
		lrg_paint_glass_init_default(&glass);
		glass.tint = tint;
		glass.frost = 0.85f;
		glass.blur_radius = (gfloat)lattice_scene_get_number(s, "panel.blur");
		glass.refraction = (gfloat)lattice_scene_get_number(s, "panel.refraction");
		glass.rim_light = (gfloat)lattice_scene_get_number(s, "panel.rim");
		glass.dispersion = (gfloat)lattice_scene_get_number(s, "panel.dispersion");
		lrg_paint_list_glass(list, x, y, width, height, &radii, &glass);
	}
	else if (self->effects.glass && g_strcmp0(material, "frosted") == 0)
		lrg_paint_list_blur(list, x, y, width, height, radius, (gfloat)lattice_scene_get_number(s, "panel.blur"),
		                    &tint);
	else
	{
		/* nothing blurs what is behind: more of the panel's own colour */
		if (g_strcmp0(material, "solid") == 0)
			tint.a = 255;
		else
			tint.a = (guint8)MAX(tint.a, 225);
		lrg_paint_list_rect(list, x, y, width, height, radius, &tint);
	}
	if (border > 0.0f)
	{
		GrlColor c = lattice_lrg_color(line, lattice_scene_get_number(s, "panel.border-opacity"));

		lrg_paint_list_border(list, x, y, width, height, radius, border, &c);
	}
	if (brackets > 0.0f)
	{
		GrlColor c = lattice_lrg_color(line, 0.95);

		paint_brackets(list, x, y, width, height, brackets, &c);
	}
}

/*
 * lattice_lrg_paint_sheet:
 *
 * A panel over other panels (the minibuffer, a page): what is under it is
 * text, not a background, so most of it is covered before the glass.
 */
void
lattice_lrg_paint_sheet(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
){
	GrlColor cover = lattice_lrg_color(self->palette.panel, 0.88);

	lrg_paint_list_rect(list, x, y, width, height, MIN(self->look_radius, MIN(width, height) * 0.5f), &cover);
	lattice_lrg_paint_panel(self, list, x, y, width, height);
}

/* The ground of what is selected or pointed at; @strength 0 to 1. */
void
lattice_lrg_paint_selection(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height,
	gdouble            strength
){
	const LatticeLrgPalette *p = &self->palette;
	gfloat radius = MIN((gfloat)lattice_scene_get_number(self->scene, "accent.radius"), height * 0.5f);
	gfloat glow = (gfloat)lattice_scene_get_number(self->scene, "accent.glow");
	GrlColor from;
	GrlColor to;
	LrgPaintGradient gradient;
	LrgCornerRadii radii;

	if (strength <= 0.0)
		return;
	lrg_corner_radii_init_uniform(&radii, radius);
	from = lattice_lrg_color(p->accent, 0.34 * strength);
	to = lattice_lrg_color(p->accent, 0.10 * strength);
	lrg_paint_gradient_init_linear(&gradient, &from, &to, 0.0f);
	lrg_paint_list_rect_ex(list, x, y, width, height, &radii, &from, &gradient, 0.0f, NULL);
	if (glow > 0.0f && strength > 0.6)
	{
		GrlColor bar = lattice_lrg_color(p->highlight, strength);
		GrlColor soft = lattice_lrg_color(p->highlight, 0.5 * strength);

		if (self->effects.bloom)
			lrg_paint_list_shadow(list, x, y + height * 0.25f, 3.0f, height * 0.5f, 1.5f, glow, 0.0f, 0.0f, 0.0f,
			                      &soft);
		lrg_paint_list_rect(list, x, y + height * 0.25f, 3.0f, height * 0.5f, 1.5f, &bar);
	}
}

/* ── choosing the look ────────────────────────────────────────────────── */

/* Applies the theme, the scene and the lrg.* settings as they are now. */
void
lattice_lrg_look_refresh(
	LatticeLrgBackend *self
){
	g_autofree gchar *wanted = lattice_config_get_string(self->config, "lrg.scene");
	g_autofree gchar *font = lattice_config_get_string(self->config, "ui.font");
	g_autoptr(LatticeScene) scene = lattice_scene_find(self->scenes, wanted);

	/* one being edited is shown instead */
	if (self->scene_draft != NULL)
		g_set_object(&scene, self->scene_draft);
	g_set_object(&self->scene, scene);
	lattice_lrg_effects_init(&self->effects, self->config);
	lattice_lrg_palette_init(&self->palette, lattice_app_get_theme(self->app), self->scene);
	self->look_radius = (gfloat)lattice_scene_get_number(self->scene, "panel.radius");
	self->look_gap = (gfloat)lattice_scene_get_number(self->scene, "panel.gap");
	self->text_size = lattice_lrg_font_size(font);
	load_fonts(self);
	self->background = effect_for(self);
	setup_particles(self);
	apply_theme(self);
	if (self->shell != NULL)
	{
		lattice_lrg_shell_relayout(self);
		lattice_lrg_panes_foreach(self, lattice_lrg_composer_look);
		lattice_lrg_panes_foreach(self, lattice_lrg_timeline_redraw);
	}
	/* ui.window_buttons may be another */
	lattice_lrg_frame_refresh(self);
	lattice_lrg_wake(self);
}

static void
on_scenes_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgBackend *self = LATTICE_LRG_BACKEND(user_data);
	g_autoptr(GListModel) scenes = lattice_scene_list_finish(result, NULL);

	(void)source;
	if (scenes != NULL && self->app != NULL)
	{
		g_auto(GStrv) warnings = NULL;
		guint i;

		g_set_object(&self->scenes, scenes);
		lattice_lrg_look_refresh(self);

		/* a mistake in the scene being used is worth a line on screen */
		warnings = lattice_scene_get_warnings(self->scene);
		for (i = 0; warnings[i] != NULL; i++)
			g_warning("scene %s: %s", lattice_scene_get_nick(self->scene), warnings[i]);
		if (warnings[0] != NULL)
		{
			g_autofree gchar *text = g_strdup_printf("Scene %s: %s", lattice_scene_get_nick(self->scene), warnings[0]);

			lattice_lrg_set_status(self, text);
		}
	}
	g_object_unref(self);
}

/* Reads the user's scenes again, off the main loop. */
void
lattice_lrg_look_load_scenes(
	LatticeLrgBackend *self
){
	lattice_scene_list_async(NULL, NULL, on_scenes_listed, g_object_ref(self));
}

static gboolean
on_scenes_settled(
	gpointer user_data
){
	LatticeLrgBackend *self = user_data;

	self->scenes_due = 0;
	lattice_lrg_look_load_scenes(self);
	return G_SOURCE_REMOVE;
}

/* A file in the scenes folder was saved: an editor writes several times */
static void
on_scenes_changed(
	GFileMonitor      *monitor,
	GFile             *file,
	GFile             *other,
	GFileMonitorEvent  event,
	gpointer           user_data
){
	LatticeLrgBackend *self = user_data;

	(void)monitor;
	(void)file;
	(void)other;
	(void)event;
	g_clear_handle_id(&self->scenes_due, g_source_remove);
	self->scenes_due = g_timeout_add(250, on_scenes_settled, self);
}

/* Watches the user's scenes, so a saved change is seen at once. */
void
lattice_lrg_look_watch_scenes(
	LatticeLrgBackend *self
){
	g_autofree gchar *dir = lattice_scene_get_user_dir();
	g_autoptr(GFile) file = g_file_new_for_path(dir);

	self->scenes_watch = g_file_monitor_directory(file, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (self->scenes_watch != NULL)
		g_signal_connect(self->scenes_watch, "changed", G_CALLBACK(on_scenes_changed), self);
}

/* The look before anything is read from disk: the shipped scenes. */
void
lattice_lrg_look_init(
	LatticeLrgBackend *self
){
	static const gchar *nicks[] = { "deep-space", "holographic", "aurora", "underwater" };
	GListStore *store = g_list_store_new(LATTICE_TYPE_SCENE);
	g_autoptr(LatticeScene) base = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(nicks); i++)
	{
		g_autoptr(LatticeScene) s = lattice_scene_new_from_yaml(nicks[i], lattice_scene_get_builtin_yaml(nicks[i]), -1,
		                                                        base, NULL, NULL);

		g_list_store_append(store, s);
		if (base == NULL)
			base = g_object_ref(s);
	}
	self->scenes = G_LIST_MODEL(store);
	self->labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->scene_list = lrg_paint_list_new();
	self->scene_renderer = lrg_paint_renderer_new();
	load_fonts(self);
	lattice_lrg_look_refresh(self);
}

/* Gives everything back; the window must still be open. */
void
lattice_lrg_look_clear(
	LatticeLrgBackend *self
){
	guint i;

	g_clear_handle_id(&self->scenes_due, g_source_remove);
	if (self->scenes_watch != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->scenes_watch, self);
		g_file_monitor_cancel(self->scenes_watch);
	}
	g_clear_object(&self->scenes_watch);
	if (self->post != NULL)
		lrg_post_processor_release(self->post);
	g_clear_object(&self->post);
	g_clear_object(&self->bloom);
	for (i = 0; i < LRG_N_BURSTS; i++)
	{
		g_clear_object(&self->particles[i]);
		g_clear_object(&self->emitters[i]);
		g_clear_object(&self->gravity[i]);
	}
	g_clear_object(&self->scene_list);
	g_clear_object(&self->scene_renderer);
	g_clear_pointer(&self->labels, g_hash_table_unref);
	for (i = 0; i < LRG_N_FACES; i++)
		g_clear_object(&self->faces[i]);
	g_clear_pointer(&self->font_names, g_free);
	g_clear_pointer(&self->preedit, g_free);
	g_clear_object(&self->theme);
	g_clear_object(&self->scene);
	g_clear_object(&self->scenes);
}

/* The bursts, over everything but a page. */
void
lattice_lrg_paint_bursts(
	LatticeLrgBackend *self,
	LrgPaintList      *list
){
	guint i;

	for (i = LRG_BURST_SEND; self->effects.particles > 0.0 && i < LRG_N_BURSTS; i++)
		paint_particles(self, list, i);
}
