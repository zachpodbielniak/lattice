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

G_END_DECLS

#endif /* LATTICE_RENDER_STYLE_H */
