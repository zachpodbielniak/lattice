/* lattice-render-style.h - how messages are drawn: the code font and colours
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_RENDER_STYLE_H
#define LATTICE_RENDER_STYLE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeCodeStyle:
 * @LATTICE_CODE_STYLE_PLAIN: monospace text in the message's own colour,
 *   blocks highlighted, nothing drawn around either
 * @LATTICE_CODE_STYLE_SLACK: inline code in a bordered pill of its own
 *   colour, blocks in a bordered box, highlighted
 * @LATTICE_CODE_STYLE_CLAUDE_CODE: inline code on a grey pill; blocks in a
 *   rounded box under their language, highlighted
 * @LATTICE_CODE_STYLE_THEME: inline code on a pill and blocks in a box, in
 *   the theme's accent and view colours, highlighted (the default)
 *
 * How inline code and code blocks in messages look (`ui.code_style`).
 * Append-only.
 */
typedef enum
{
	LATTICE_CODE_STYLE_PLAIN,
	LATTICE_CODE_STYLE_SLACK,
	LATTICE_CODE_STYLE_CLAUDE_CODE,
	LATTICE_CODE_STYLE_THEME
} LatticeCodeStyle;

GType
lattice_code_style_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CODE_STYLE (lattice_code_style_get_type ())

LatticeCodeStyle
lattice_code_style_from_string(
	const gchar *value
);

LatticeCodeStyle
lattice_code_style_from_config(
	LatticeConfig *config
);

const gchar *
lattice_code_style_get_web_css(
	LatticeCodeStyle style
);

#define LATTICE_TYPE_RENDER_STYLE (lattice_render_style_get_type ())
G_DECLARE_FINAL_TYPE(LatticeRenderStyle, lattice_render_style, LATTICE, RENDER_STYLE, GObject)

LatticeRenderStyle *
lattice_render_style_get_default(void);

void
lattice_render_style_set_code_colors(
	LatticeRenderStyle  *self,
	const gchar * const *colors
);

const gchar *
lattice_render_style_get_code_color(
	LatticeRenderStyle *self,
	guint               token
);

void
lattice_render_style_set_monospace(
	LatticeRenderStyle *self,
	const gchar        *font
);

const gchar *
lattice_render_style_get_monospace(
	LatticeRenderStyle *self
);

void
lattice_render_style_set_code_style(
	LatticeRenderStyle *self,
	LatticeCodeStyle    style
);

LatticeCodeStyle
lattice_render_style_get_code_style(
	LatticeRenderStyle *self
);

G_END_DECLS

#endif /* LATTICE_RENDER_STYLE_H */
