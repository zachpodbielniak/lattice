/* lattice-lrg-frame-model.c - which buttons the title bar has, and where
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Without libregnum, so it is tested in every build.
 */

#include "lattice-lrg-models.h"

#include <string.h>

/*
 * lattice_lrg_frame_layout:
 *
 * Reads a button layout as the desktops write it (GNOME's
 * org.gnome.desktop.wm.preferences button-layout): the names left of the
 * colon stand on the left, the others on the right.  What is no button of
 * ours (appmenu, icon, spacer) is left out, and so is one that was there
 * already.  NULL is close, minimize and maximize on the right.
 */
void
lattice_lrg_frame_layout(
	const gchar           *layout,
	LatticeLrgFrameLayout *out
){
	static const struct { const gchar *name; LatticeLrgFrameButton button; } names[] = {
		{ "minimize", LATTICE_LRG_FRAME_MINIMIZE }, { "maximize", LATTICE_LRG_FRAME_MAXIMIZE }, { "close", LATTICE_LRG_FRAME_CLOSE }
	};
	g_auto(GStrv) sides = g_strsplit(layout != NULL ? layout : ":minimize,maximize,close", ":", 2);
	guint seen = 0;
	guint side;
	guint i;
	guint k;

	memset(out, 0, sizeof(*out));
	for (side = 0; side < 2 && sides[side] != NULL; side++)
	{
		g_auto(GStrv) parts = g_strsplit(sides[side], ",", -1);

		for (i = 0; parts[i] != NULL; i++)
			for (k = 0; k < G_N_ELEMENTS(names); k++)
			{
				if (strcmp(g_strstrip(parts[i]), names[k].name) != 0 || (seen & (1u << names[k].button)) != 0)
					continue;
				seen |= 1u << names[k].button;
				if (side == 0)
					out->left[out->n_left++] = names[k].button;
				else
					out->right[out->n_right++] = names[k].button;
			}
	}
}

/*
 * lattice_lrg_frame_edge:
 *
 * Which edges of a @width by @height window the pointer is on: bit 0 the
 * top, 1 the bottom, 2 the left, 3 the right; two at a corner, which reaches
 * further along the edges than they are thick.
 */
guint
lattice_lrg_frame_edge(
	gdouble x,
	gdouble y,
	gdouble width,
	gdouble height
){
	const gdouble thick = 6.0;
	const gdouble corner = 18.0;
	guint edges = 0;
	gboolean on;

	if (x < 0.0 || y < 0.0 || x >= width || y >= height)
		return 0;
	on = x < thick || y < thick || x >= width - thick || y >= height - thick;
	if (!on)
		return 0;
	if (y < thick || (y < corner && (x < thick || x >= width - thick)))
		edges |= 1u;
	else if (y >= height - thick || (y >= height - corner && (x < thick || x >= width - thick)))
		edges |= 2u;
	if (x < thick || (x < corner && (y < thick || y >= height - thick)))
		edges |= 4u;
	else if (x >= width - thick || (x >= width - corner && (y < thick || y >= height - thick)))
		edges |= 8u;
	return edges;
}
