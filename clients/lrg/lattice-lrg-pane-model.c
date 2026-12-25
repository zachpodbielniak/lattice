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

/* Equal shares; the large one of "main" gets three fifths. */
void
lattice_lrg_tile_shares_init(
	LatticeLrgTileShares *shares,
	const gchar          *layout
){
	guint i;

	for (i = 0; i < LATTICE_LRG_MAX_PANES; i++)
		shares->columns[i] = shares->rows[i] = 1.0;
	if (g_strcmp0(layout, "main") == 0)
	{
		shares->columns[0] = 3.0;
		shares->columns[1] = 2.0;
	}
}

/* The @i-th of @n pieces of @length with @gap between them, as large as their @shares. */
static void
piece(
	const gdouble *shares,
	guint          n,
	guint          i,
	gdouble        length,
	gdouble        gap,
	gdouble       *at,
	gdouble       *size
){
	gdouble usable = MAX(0.0, length - gap * (gdouble)(n - 1));
	gdouble all = 0.0;
	gdouble before = 0.0;
	guint k;

	for (k = 0; k < n; k++)
	{
		all += shares[k];
		if (k < i)
			before += shares[k];
	}
	*size = usable * shares[i] / all;
	*at = usable * before / all + (gdouble)i * gap;
}

/* The columns of a grid of @n. */
static guint
grid_columns(
	guint n
){
	guint cols = 1;

	while (cols * cols < n)
		cols++;
	return cols;
}

/*
 * lattice_lrg_tiles_place:
 *
 * Where pane @i of @n goes in an area of @width by @height, @gap apart.
 * @shares is what the dividers were dragged to, NULL for the usual ones.
 */
LatticeLrgTile
lattice_lrg_tiles_place(
	const gchar                *layout,
	const LatticeLrgTileShares *shares,
	guint                       n,
	guint                       i,
	gdouble                     width,
	gdouble                     height,
	gdouble                     gap
){
	LatticeLrgTile t = { 0.0, 0.0, width, height };
	LatticeLrgTileShares usual;

	g_return_val_if_fail(n > 0 && n <= LATTICE_LRG_MAX_PANES && i < n, t);
	if (n == 1)
		return t;
	lattice_lrg_tile_shares_init(&usual, layout);
	if (shares == NULL)
		shares = &usual;
	if (g_strcmp0(layout, "rows") == 0)
		piece(shares->rows, n, i, height, gap, &t.y, &t.height);
	else if (g_strcmp0(layout, "grid") == 0)
	{
		guint cols = grid_columns(n);
		guint rows = (n + cols - 1) / cols;
		guint row = i / cols;
		guint here = MIN(cols, n - row * cols);

		piece(shares->rows, rows, row, height, gap, &t.y, &t.height);
		/* a last row that is not full shares its width all the same */
		piece(here == cols ? shares->columns : usual.columns, here, i % cols, width, gap, &t.x, &t.width);
	}
	else if (g_strcmp0(layout, "main") == 0)
	{
		piece(shares->columns, 2, MIN(i, 1), width, gap, &t.x, &t.width);
		if (i > 0)
			piece(shares->rows, n - 1, i - 1, height, gap, &t.y, &t.height);
	}
	else
		piece(shares->columns, n, i, width, gap, &t.x, &t.width);
	return t;
}

/* Which of the gaps between @n pieces @at is in, or -1. */
static gint
gap_at(
	const gdouble *shares,
	guint          n,
	gdouble        length,
	gdouble        gap,
	gdouble        at
){
	/* a gap too thin to hit reaches a little into what is beside it */
	gdouble more = MAX(0.0, (LATTICE_LRG_EDGE_MIN - gap) * 0.5);
	guint i;

	for (i = 0; i + 1 < n; i++)
	{
		gdouble from;
		gdouble size;

		piece(shares, n, i, length, gap, &from, &size);
		if (at >= from + size - more && at < from + size + gap + more)
			return (gint)i;
	}
	return -1;
}

/*
 * lattice_lrg_tiles_edge_at:
 *
 * The divider at @x, @y, if there is one: between two columns or two rows.
 */
gboolean
lattice_lrg_tiles_edge_at(
	const gchar                *layout,
	const LatticeLrgTileShares *shares,
	guint                       n,
	gdouble                     width,
	gdouble                     height,
	gdouble                     gap,
	gdouble                     x,
	gdouble                     y,
	LatticeLrgTileEdge         *edge
){
	guint columns = 1;
	guint rows = 1;
	gint at;

	if (n < 2 || n > LATTICE_LRG_MAX_PANES || x < 0.0 || y < 0.0 || x >= width || y >= height)
		return FALSE;
	if (g_strcmp0(layout, "rows") == 0)
		rows = n;
	else if (g_strcmp0(layout, "grid") == 0)
	{
		gdouble from;
		gdouble size;

		columns = grid_columns(n);
		rows = (n + columns - 1) / columns;
		/* beside a last row that is not full there are no columns to move */
		piece(shares->rows, rows, rows - 1, height, gap, &from, &size);
		if (n % columns != 0 && y >= from)
			columns = 1;
	}
	else if (g_strcmp0(layout, "main") == 0)
	{
		LatticeLrgTile large = lattice_lrg_tiles_place(layout, shares, n, 0, width, height, gap);

		columns = 2;
		rows = x >= large.width + gap ? n - 1 : 1;
	}
	else
		columns = n;
	if ((at = gap_at(shares->columns, columns, width, gap, x)) >= 0)
	{
		edge->column = TRUE;
		edge->count = columns;
	}
	else if ((at = gap_at(shares->rows, rows, height, gap, y)) >= 0)
	{
		edge->column = FALSE;
		edge->count = rows;
	}
	else
		return FALSE;
	edge->index = (guint)at;
	return TRUE;
}

/*
 * lattice_lrg_tiles_move_edge:
 *
 * Puts the middle of a divider at @at of @length, as far as the two beside it
 * stay @least long.  The others keep their size.
 */
void
lattice_lrg_tiles_move_edge(
	LatticeLrgTileShares     *shares,
	const LatticeLrgTileEdge *edge,
	gdouble                   length,
	gdouble                   gap,
	gdouble                   at,
	gdouble                   least
){
	gdouble *of = edge->column ? shares->columns : shares->rows;
	gdouble both = of[edge->index] + of[edge->index + 1];
	gdouble first;
	gdouble size;
	gdouble next;
	gdouble rest;

	piece(of, edge->count, edge->index, length, gap, &first, &size);
	piece(of, edge->count, edge->index + 1, length, gap, &rest, &next);
	size += next;
	if (size <= least * 2.0)
		return;
	of[edge->index] = both * CLAMP(at - gap * 0.5 - first, least, size - least) / size;
	of[edge->index + 1] = both - of[edge->index];
}

/*
 * lattice_lrg_info_width:
 * @layout: how the panes are arranged
 * @panes: how many there are
 * @width: what the panes and the room's panel have together
 *
 * Returns: how wide the panel is, or 0 when a pane would be left with too
 *   little to be read
 */
gfloat
lattice_lrg_info_width(
	const gchar *layout,
	guint        panes,
	gfloat       width,
	gfloat       gap
){
	gfloat wide = (gfloat)(gint)(CLAMP(width * 0.28f, LATTICE_LRG_INFO_MIN, LATTICE_LRG_INFO_MAX) + 0.5f);
	gdouble rest = (gdouble)(width - wide - gap);
	guint i;

	if (panes == 0 || panes > LATTICE_LRG_MAX_PANES || rest < (gdouble)LATTICE_LRG_INFO_LEAVE)
		return 0.0f;
	for (i = 0; panes > 1 && i < panes; i++)
		if (lattice_lrg_tiles_place(layout, NULL, panes, i, rest, 1000.0, gap).width < LATTICE_LRG_PANE_MIN_WIDTH)
			return 0.0f;
	return wide;
}
