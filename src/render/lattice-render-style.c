/* lattice-render-style.c - how messages are drawn: the code font and colours
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What message rendering takes from the app's appearance, held in one
 * place for the whole process: the code font (ui.monospace_font, a Pango
 * description), the look of code (ui.code_style, LatticeCodeStyle) and
 * the colour of each kind of code token (LatticeCodeToken), which the app
 * sets from the active theme (lattice_theme_get_code_color()).  Rendering reads it
 * (lattice-rich-text.c bakes it into Pango markup); ::changed tells the
 * timelines to render their messages again (lattice-timeline-model.c), so
 * a new theme, code font or code style shows in every open room at once.
 */

#include "lattice.h"

#include <string.h>

/* ── LatticeCodeStyle ────────────────────────────────────────────────── */

static const GEnumValue code_style_values[] = {
	{ LATTICE_CODE_STYLE_PLAIN, "LATTICE_CODE_STYLE_PLAIN", "plain" },
	{ LATTICE_CODE_STYLE_SLACK, "LATTICE_CODE_STYLE_SLACK", "slack" },
	{ LATTICE_CODE_STYLE_CLAUDE_CODE, "LATTICE_CODE_STYLE_CLAUDE_CODE", "claude-code" },
	{ LATTICE_CODE_STYLE_THEME, "LATTICE_CODE_STYLE_THEME", "theme" },
	{ 0, NULL, NULL }
};

/**
 * lattice_code_style_get_type:
 *
 * Returns: the #GType of #LatticeCodeStyle
 */
GType
lattice_code_style_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeCodeStyle"),
		                                              code_style_values));
	return (GType)id;
}

/**
 * lattice_code_style_from_string:
 * @value: (nullable): the value of `ui.code_style`
 *
 * Returns: the style named so, %LATTICE_CODE_STYLE_PLAIN for anything else
 */
LatticeCodeStyle
lattice_code_style_from_string(
	const gchar *value
){
	guint i;

	for (i = 0; code_style_values[i].value_nick != NULL; i++)
		if (g_strcmp0(code_style_values[i].value_nick, value) == 0)
			return (LatticeCodeStyle)code_style_values[i].value;
	return LATTICE_CODE_STYLE_PLAIN;
}

/**
 * lattice_code_style_from_config:
 * @config: a #LatticeConfig
 *
 * The look the user chose: %LATTICE_CODE_STYLE_SLACK with
 * `ui.corporate_code_style`, `ui.code_style` otherwise.
 *
 * Returns: the style
 *
 * Since: 0.78.0
 */
LatticeCodeStyle
lattice_code_style_from_config(
	LatticeConfig *config
){
	g_autofree gchar *style = NULL;

	g_return_val_if_fail(LATTICE_IS_CONFIG(config), LATTICE_CODE_STYLE_PLAIN);
	if (lattice_config_get_boolean(config, "ui.corporate_code_style"))
		return LATTICE_CODE_STYLE_SLACK;
	style = lattice_config_get_string(config, "ui.code_style");
	return lattice_code_style_from_string(style);
}

/**
 * lattice_code_style_get_web_css:
 * @style: a #LatticeCodeStyle (`ui.code_style`)
 *
 * The rules that give code in a browser's messages its look, over the
 * web frontend's own stylesheet (which is %LATTICE_CODE_STYLE_PLAIN).
 * Written in lattice_theme_get_web_css()'s colour properties only.
 *
 * Returns: (transfer none): the CSS, empty for %LATTICE_CODE_STYLE_PLAIN
 */
const gchar *
lattice_code_style_get_web_css(
	LatticeCodeStyle style
){
	switch (style)
	{
	case LATTICE_CODE_STYLE_SLACK:
		/* A browser without light-dark() keeps the line before it */
		return "body .body .content code { color: var(--error-color); color: light-dark(rgb(224 30 90), rgb(232 145 45));"
		       " background: color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 5%);"
		       " border: 1px solid color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 20%);"
		       " border-radius: 5px; padding: 0.1em 0.35em; }\n"
		       "body .body .content a code { color: inherit; }\n"
		       /* what a spoiler covers stays covered */
		       "body .body .content [data-mx-spoiler] code { color: inherit; background: none;"
		       " border-color: transparent; }\n"
		       "body .body .content pre { color: var(--view-fg-color);"
		       " background: color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 4%);"
		       " border: 1px solid color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 20%);"
		       " border-radius: 5px; padding: 0.5rem 0.75rem; }\n"
		       "body .body .content pre code { color: inherit; background: none; border: none; padding: 0; }\n";
	case LATTICE_CODE_STYLE_CLAUDE_CODE:
		return "body .body .content code { color: inherit;"
		       " background: color-mix(in srgb, currentColor 15%, transparent);"
		       " border-radius: 5px; padding: 0.15em 0.35em; }\n"
		       "body .body .content a code { color: inherit; }\n"
		       "body .body .content [data-mx-spoiler] code { color: inherit; background: none; }\n"
		       "body .body .content pre { color: var(--view-fg-color);"
		       " background: color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 4%);"
		       " border: 1px solid color-mix(in srgb, var(--view-bg-color), var(--view-fg-color) 14%);"
		       " border-radius: 12px; padding: 0.75rem 1rem; margin: 0.4rem 0; }\n"
		       "body .body .content pre code { color: inherit; background: none; padding: 0; }\n";
	case LATTICE_CODE_STYLE_THEME:
		return "body .body .content code { color: var(--accent-color);"
		       " background: color-mix(in srgb, var(--view-bg-color), var(--accent-color) 10%);"
		       " border: 1px solid color-mix(in srgb, var(--view-bg-color), var(--accent-color) 30%);"
		       " border-radius: 5px; padding: 0.1em 0.35em; }\n"
		       "body .body .content a code { color: inherit; }\n"
		       "body .body .content [data-mx-spoiler] code { color: inherit; background: none;"
		       " border-color: transparent; }\n"
		       "body .body .content pre { color: var(--view-fg-color); background: var(--view-bg-color);"
		       " border: 1px solid color-mix(in srgb, var(--view-bg-color), var(--accent-color) 30%);"
		       " border-radius: 8px; padding: 0.5rem 0.75rem; }\n"
		       "body .body .content pre code { color: inherit; background: none; border: none; padding: 0; }\n";
	case LATTICE_CODE_STYLE_PLAIN:
	default:
		return "";
	}
}

/* ── LatticeRenderStyle ──────────────────────────────────────────────── */

struct _LatticeRenderStyle
{
	GObject  parent_instance;

	gchar   *colors[LATTICE_CODE_TOKEN_COUNT];  /* "#rrggbb" or NULL */
	gchar   *monospace;
	LatticeCodeStyle code_style;
};

G_DEFINE_FINAL_TYPE(LatticeRenderStyle, lattice_render_style, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
lattice_render_style_finalize(
	GObject *object
){
	LatticeRenderStyle *self = LATTICE_RENDER_STYLE(object);
	guint i;

	for (i = 0; i < LATTICE_CODE_TOKEN_COUNT; i++)
		g_free(self->colors[i]);
	g_free(self->monospace);
	G_OBJECT_CLASS(lattice_render_style_parent_class)->finalize(object);
}

static void
lattice_render_style_class_init(
	LatticeRenderStyleClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_render_style_finalize;
	/**
	 * LatticeRenderStyle::changed:
	 * @self: the style
	 *
	 * The code font, the code style or a code colour changed: rendered messages are stale.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
}

static void
lattice_render_style_init(
	LatticeRenderStyle *self
){
	(void)self;
}

/**
 * lattice_render_style_get_default:
 *
 * Returns: (transfer none): the process's render style
 */
LatticeRenderStyle *
lattice_render_style_get_default(void)
{
	static LatticeRenderStyle *style = NULL;

	if (g_once_init_enter(&style))
		g_once_init_leave(&style, g_object_new(LATTICE_TYPE_RENDER_STYLE, NULL));
	return style;
}

/* Whether @value is "#rrggbb". */
static gboolean
is_hex_color(
	const gchar *value
){
	guint i;

	if (value == NULL || strlen(value) != 7 || value[0] != '#')
		return FALSE;
	for (i = 1; i < 7; i++)
		if (!g_ascii_isxdigit(value[i]))
			return FALSE;
	return TRUE;
}

/**
 * lattice_render_style_set_code_colors:
 * @self: a #LatticeRenderStyle
 * @colors: (array zero-terminated=1) (nullable): one "#rrggbb" per
 *   #LatticeCodeToken from %LATTICE_CODE_TOKEN_KEYWORD on, in the enum's
 *   order (an empty string or anything else leaves a kind uncoloured);
 *   %NULL for none
 *
 * Sets the colours of code tokens; ::changed when they differ.
 */
void
lattice_render_style_set_code_colors(
	LatticeRenderStyle  *self,
	const gchar * const *colors
){
	gboolean changed = FALSE;
	guint i;
	guint n = (colors != NULL) ? g_strv_length((gchar **)colors) : 0;

	g_return_if_fail(LATTICE_IS_RENDER_STYLE(self));
	for (i = LATTICE_CODE_TOKEN_KEYWORD; i < LATTICE_CODE_TOKEN_COUNT; i++)
	{
		const gchar *value = (i - 1 < n) ? colors[i - 1] : NULL;

		if (!is_hex_color(value))
			value = NULL;
		if (g_strcmp0(value, self->colors[i]) == 0)
			continue;
		g_free(self->colors[i]);
		self->colors[i] = g_strdup(value);
		changed = TRUE;
	}
	if (changed)
		g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_render_style_get_code_color:
 * @self: a #LatticeRenderStyle
 * @token: a #LatticeCodeToken
 *
 * Returns: (transfer none) (nullable): its colour, "#rrggbb", or %NULL
 */
const gchar *
lattice_render_style_get_code_color(
	LatticeRenderStyle *self,
	guint               token
){
	g_return_val_if_fail(LATTICE_IS_RENDER_STYLE(self), NULL);
	return (token > LATTICE_CODE_TOKEN_NONE && token < LATTICE_CODE_TOKEN_COUNT) ? self->colors[token] : NULL;
}

/**
 * lattice_render_style_set_monospace:
 * @self: a #LatticeRenderStyle
 * @font: (nullable): the code font, a Pango description ("JetBrains Mono
 *   10"); %NULL or empty for "monospace"
 *
 * Sets the code font; ::changed when it differs.
 */
void
lattice_render_style_set_monospace(
	LatticeRenderStyle *self,
	const gchar        *font
){
	g_return_if_fail(LATTICE_IS_RENDER_STYLE(self));
	if (font != NULL && *font == '\0')
		font = NULL;
	if (g_strcmp0(font, self->monospace) == 0)
		return;
	g_free(self->monospace);
	self->monospace = g_strdup(font);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_render_style_get_monospace:
 * @self: a #LatticeRenderStyle
 *
 * Returns: (transfer none) (nullable): the code font, or %NULL
 */
const gchar *
lattice_render_style_get_monospace(
	LatticeRenderStyle *self
){
	g_return_val_if_fail(LATTICE_IS_RENDER_STYLE(self), NULL);
	return self->monospace;
}

/**
 * lattice_render_style_set_code_style:
 * @self: a #LatticeRenderStyle
 * @style: how code in messages looks (`ui.code_style`)
 *
 * Sets the look of code; ::changed when it differs.
 */
void
lattice_render_style_set_code_style(
	LatticeRenderStyle *self,
	LatticeCodeStyle    style
){
	g_return_if_fail(LATTICE_IS_RENDER_STYLE(self));
	if (style == self->code_style)
		return;
	self->code_style = style;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_render_style_get_code_style:
 * @self: a #LatticeRenderStyle
 *
 * Returns: how code in messages looks
 */
LatticeCodeStyle
lattice_render_style_get_code_style(
	LatticeRenderStyle *self
){
	g_return_val_if_fail(LATTICE_IS_RENDER_STYLE(self), LATTICE_CODE_STYLE_PLAIN);
	return self->code_style;
}
