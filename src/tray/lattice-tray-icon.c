/* lattice-tray-icon.c - the tray icon, drawn without a toolkit
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The daemon has no toolkit to draw with, and a name of an installed icon
 * is not enough: a copy that runs from a build tree has none installed,
 * and not every panel looks names up.  So this draws the same mark as the
 * window's icon (clients/gtk/lattice-gtk-tray-icon.c): the logo's dark
 * tile, one hexagon of its chain with its corners, and a dot when there is
 * something unread.  Every pixel is the average of a grid of samples,
 * which is all the smoothing a panel icon needs.
 */

#include "lattice.h"

#include <math.h>

/* samples per pixel, each way */
#define SAMPLES (4)

/* what panels draw: 16 to 24 pixels, and the same at twice and more */
static const gint sizes[] = { 16, 20, 22, 24, 32, 44, 48, 64, 96 };

typedef struct
{
	gdouble r;
	gdouble g;
	gdouble b;
	gdouble a;
} Colour;

static Colour
hex(
	guint32 rgb
){
	Colour c;

	c.r = ((rgb >> 16) & 0xff) / 255.0;
	c.g = ((rgb >> 8) & 0xff) / 255.0;
	c.b = (rgb & 0xff) / 255.0;
	c.a = 1.0;
	return c;
}

/* The distance of (x, y) from the line between two points. */
static gdouble
line_distance(
	gdouble x,
	gdouble y,
	gdouble x0,
	gdouble y0,
	gdouble x1,
	gdouble y1
){
	gdouble dx = x1 - x0;
	gdouble dy = y1 - y0;
	gdouble t = CLAMP(((x - x0) * dx + (y - y0) * dy) / (dx * dx + dy * dy), 0.0, 1.0);

	return hypot(x - (x0 + t * dx), y - (y0 + t * dy));
}

/* The distance of (x, y) from a rounded square around the centre: below 0
 * inside. */
static gdouble
tile_distance(
	gdouble x,
	gdouble y,
	gdouble centre,
	gdouble half,
	gdouble radius
){
	gdouble qx = fabs(x - centre) - (half - radius);
	gdouble qy = fabs(y - centre) - (half - radius);

	return hypot(MAX(qx, 0.0), MAX(qy, 0.0)) + MIN(MAX(qx, qy), 0.0) - radius;
}

/* What is at (x, y) of an icon @size pixels wide. */
static Colour
sample(
	gdouble  x,
	gdouble  y,
	gdouble  size,
	gboolean unread
){
	/* the logo's colours */
	static const guint32 corner[6] = { 0xa8b4ff, 0x74c7ec, 0x74c7ec, 0xa8b4ff, 0xcba6f7, 0xcba6f7 };
	gdouble edge = MAX(1.0, size / 22.0);
	gdouble radius = size * 0.31;
	gdouble width = MAX(1.6, size * 0.085);
	gdouble dot = MAX(1.5, size * 0.085);
	gdouble centre = size / 2;
	gdouble tile;
	Colour none = { 0, 0, 0, 0 };
	Colour c;
	guint i;

	if (unread)
	{
		gdouble r = size * 0.2;
		gdouble d = hypot(x - (size - r), y - (size - r));

		if (d <= r)
			return hex(0xd20f39);
		/* a dark gap keeps it apart from the hexagon */
		if (d <= r + edge)
			return hex(0x1e1e2e);
	}
	tile = tile_distance(x, y, centre, centre, size * 0.22);
	if (tile > 0)
		return none;
	if (tile > -edge)
		return hex(0x7f84a8);
	for (i = 0; i < 6; i++)
	{
		if (hypot(x - (centre + radius * cos(i * G_PI / 3)), y - (centre + radius * sin(i * G_PI / 3))) <= dot)
			return hex(corner[i]);
	}
	for (i = 0; i < 6; i++)
	{
		if (line_distance(x, y, centre + radius * cos(i * G_PI / 3), centre + radius * sin(i * G_PI / 3),
		                  centre + radius * cos((i + 1) * G_PI / 3),
		                  centre + radius * sin((i + 1) * G_PI / 3)) <= width / 2)
		{
			/* from the logo's violet above to its blue below */
			gdouble t = CLAMP((y / size - 0.2) / 0.6, 0.0, 1.0);
			Colour top = hex(0xcba6f7);
			Colour bottom = hex(0x74c7ec);

			c.r = top.r + t * (bottom.r - top.r);
			c.g = top.g + t * (bottom.g - top.g);
			c.b = top.b + t * (bottom.b - top.b);
			c.a = 1.0;
			return c;
		}
	}
	return hex(0x1e1e2e);
}

/* One size, as lattice_tray_make_pixmap() takes it: premultiplied ARGB. */
static GVariant *
draw(
	gint     size,
	gboolean unread
){
	g_autofree guint32 *pixels = g_new(guint32, (gsize)size * (gsize)size);
	gint x;
	gint y;

	for (y = 0; y < size; y++)
	{
		for (x = 0; x < size; x++)
		{
			Colour sum = { 0, 0, 0, 0 };
			gint i;

			for (i = 0; i < SAMPLES * SAMPLES; i++)
			{
				Colour c = sample(x + (i % SAMPLES + 0.5) / SAMPLES, y + (i / SAMPLES + 0.5) / SAMPLES, size, unread);

				sum.r += c.r * c.a;
				sum.g += c.g * c.a;
				sum.b += c.b * c.a;
				sum.a += c.a;
			}
			pixels[y * size + x] = ((guint32)(sum.a * 255 / (SAMPLES * SAMPLES) + 0.5) << 24) |
			                       ((guint32)(sum.r * 255 / (SAMPLES * SAMPLES) + 0.5) << 16) |
			                       ((guint32)(sum.g * 255 / (SAMPLES * SAMPLES) + 0.5) << 8) |
			                       (guint32)(sum.b * 255 / (SAMPLES * SAMPLES) + 0.5);
		}
	}
	return lattice_tray_make_pixmap((const guint8 *)pixels, (gsize)size * (gsize)size * 4, size, size, size * 4);
}

/**
 * lattice_tray_draw_icon:
 * @unread: whether to mark that there is something unread
 *
 * Draws lattice's icon in the sizes panels use, without a toolkit.
 *
 * Returns: (transfer floating): the pixmaps, for lattice_tray_set_icon()
 */
GVariant *
lattice_tray_draw_icon(
	gboolean unread
){
	GVariantBuilder builder;
	guint i;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a(iiay)"));
	for (i = 0; i < G_N_ELEMENTS(sizes); i++)
		g_variant_builder_add_value(&builder, draw(sizes[i], unread));
	return g_variant_builder_end(&builder);
}
