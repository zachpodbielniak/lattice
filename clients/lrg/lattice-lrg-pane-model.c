/* lattice-lrg-pane-model.c - where each of several conversations goes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The layouts of ui.tile_layout, the ones GTK has:
 *
 *   columns  side by side             rows  one above another
 *   grid     as square as it goes     main  one large, the rest stacked beside it
 */

#include "lattice-lrg-models.h"

#include <string.h>

static const gchar *layouts[] = { "columns", "rows", "grid", "main" };

/* The layout after @layout; the first after one that is not known. */
const gchar *
lattice_lrg_tiles_next(
	const gchar *layout
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(layouts); i++)
		if (g_strcmp0(layouts[i], layout) == 0)
			return layouts[(i + 1) % G_N_ELEMENTS(layouts)];
	return layouts[0];
}

/* The @i-th of @n pieces of @length with @gap between them. */
static void
piece(
	guint    n,
	guint    i,
	gdouble  length,
	gdouble  gap,
	gdouble *at,
	gdouble *size
){
	*size = MAX(0.0, (length - gap * (gdouble)(n - 1)) / (gdouble)n);
	*at = (gdouble)i * (*size + gap);
}

/*
 * lattice_lrg_tiles_place:
 *
 * Where pane @i of @n goes in an area of @width by @height, @gap apart.
 */
LatticeLrgTile
lattice_lrg_tiles_place(
	const gchar *layout,
	guint        n,
	guint        i,
	gdouble      width,
	gdouble      height,
	gdouble      gap
){
	LatticeLrgTile t = { 0.0, 0.0, width, height };

	g_return_val_if_fail(n > 0 && i < n, t);
	if (n == 1)
		return t;
	if (g_strcmp0(layout, "rows") == 0)
		piece(n, i, height, gap, &t.y, &t.height);
	else if (g_strcmp0(layout, "grid") == 0)
	{
		guint cols = 1;
		guint rows;
		guint row;

		while (cols * cols < n)
			cols++;
		rows = (n + cols - 1) / cols;
		row = i / cols;
		piece(rows, row, height, gap, &t.y, &t.height);
		/* a last row that is not full shares its width all the same */
		piece(MIN(cols, n - row * cols), i % cols, width, gap, &t.x, &t.width);
	}
	else if (g_strcmp0(layout, "main") == 0)
	{
		gdouble large = MAX(0.0, (width - gap) * 0.6);

		if (i == 0)
			t.width = large;
		else
		{
			t.x = large + gap;
			t.width = MAX(0.0, width - t.x);
			piece(n - 1, i - 1, height, gap, &t.y, &t.height);
		}
	}
	else
		piece(n, i, width, gap, &t.x, &t.width);
	return t;
}
