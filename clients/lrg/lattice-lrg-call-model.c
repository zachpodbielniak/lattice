/* lattice-lrg-call-model.c - where the pictures of a call and the squares of a board go
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * No libregnum here: tested in every build (tests/test-lrg-models.c).
 */

#include "lattice-lrg-models.h"

#include <math.h>

/* What a tile looks best as: between a camera's 16:9 and a face */
#define ASPECT (1.45)

/* The columns that make the smallest side of @n tiles largest. */
static guint
best_columns(
	guint   n,
	gdouble width,
	gdouble height,
	gdouble gap
){
	gdouble best = -1.0;
	guint found = 1;
	guint columns;

	for (columns = 1; columns <= n; columns++)
	{
		guint rows = (n + columns - 1) / columns;
		gdouble w = (width - gap * (gdouble)(columns - 1)) / (gdouble)columns;
		gdouble h = (height - gap * (gdouble)(rows - 1)) / (gdouble)rows;
		gdouble size = MIN(w, h * ASPECT);

		if (size > best + 0.5)
		{
			best = size;
			found = columns;
		}
	}
	return found;
}

/*
 * lattice_lrg_call_place:
 *
 * The place of participant @index of @n in an area: a grid whose last row is
 * centred, or with @strip one row of tiles that are no wider than their
 * height needs.
 */
LatticeLrgTile
lattice_lrg_call_place(
	guint    n,
	guint    index,
	gboolean strip,
	gdouble  width,
	gdouble  height,
	gdouble  gap
){
	LatticeLrgTile t = { 0.0, 0.0, 0.0, 0.0 };
	guint columns;
	guint rows;
	guint row;
	guint here;

	if (n == 0 || index >= n || width <= 0.0 || height <= 0.0)
		return t;
	columns = strip ? n : best_columns(n, width, height, gap);
	rows = (n + columns - 1) / columns;
	row = index / columns;
	here = row + 1 == rows ? n - row * columns : columns;
	t.width = MAX(1.0, (width - gap * (gdouble)(columns - 1)) / (gdouble)columns);
	t.height = MAX(1.0, (height - gap * (gdouble)(rows - 1)) / (gdouble)rows);
	if (strip)
		t.width = MIN(t.width, t.height * ASPECT);
	t.x = (width - (t.width + gap) * (gdouble)here + gap) * 0.5 + (gdouble)(index % columns) * (t.width + gap);
	t.y = (gdouble)row * (t.height + gap);
	return t;
}

/*
 * lattice_lrg_picture_cover:
 *
 * The part of a @width x @height picture that fills a @to_width x @to_height
 * place without being stretched: its middle.
 */
LatticeLrgTile
lattice_lrg_picture_cover(
	gdouble width,
	gdouble height,
	gdouble to_width,
	gdouble to_height
){
	LatticeLrgTile t = { 0.0, 0.0, MAX(0.0, width), MAX(0.0, height) };
	gdouble scale;

	if (width <= 0.0 || height <= 0.0 || to_width <= 0.0 || to_height <= 0.0)
		return t;
	scale = MAX(to_width / width, to_height / height);
	t.width = MIN(width, to_width / scale);
	t.height = MIN(height, to_height / scale);
	t.x = (width - t.width) * 0.5;
	t.y = (height - t.height) * 0.5;
	return t;
}

/*
 * lattice_lrg_frame_is_sound:
 *
 * Whether @size bytes hold what a picture says of itself: RGBA, @stride
 * bytes a row, no side longer than @most.
 */
gboolean
lattice_lrg_frame_is_sound(
	gsize size,
	guint width,
	guint height,
	guint stride,
	guint most
){
	return width > 0 && height > 0 && width <= most && height <= most && stride >= width * 4 &&
	       size >= (gsize)stride * (height - 1) + (gsize)width * 4;
}

/* ── the squares of a chess board ─────────────────────────────────────── */

/* The square drawn at a row from the top and a column; @flip for black, who sits below. */
guint
lattice_lrg_chess_square(
	gboolean flip,
	guint    row,
	guint    col
){
	return flip ? row * 8 + (7 - col) : (7 - row) * 8 + col;
}

/* Where @square is drawn. */
void
lattice_lrg_chess_place(
	gboolean  flip,
	guint     square,
	guint    *row,
	guint    *col
){
	*row = flip ? square / 8 : 7 - square / 8;
	*col = flip ? 7 - square % 8 : square % 8;
}
