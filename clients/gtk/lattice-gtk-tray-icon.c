/* lattice-gtk-tray-icon.c - drawing the tray icon
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The logo is a chain of three hexagons in thin lines, which a panel's 16
 * to 24 pixels turn into a plain dark square.  So the icon is drawn here,
 * at each size a panel asks for: the logo's dark tile with one hexagon of
 * the chain in lines that stay a pixel wide or more, and a light edge, so
 * the tile shows on a dark panel as well.  With unread messages the count
 * lies over the lower part in a badge, its digits as large as fit: a
 * panel icon has no room for a small one.
 */

#include "lattice-gtk-private.h"

#include <math.h>
#include <string.h>

/* what panels draw: 16 to 24 pixels, and the same at twice and more */
static const gint sizes[] = { 16, 20, 22, 24, 32, 44, 48, 64, 96 };

static void
set_hex(
	cairo_t *cr,
	guint32  rgb
){
	cairo_set_source_rgb(cr, ((rgb >> 16) & 0xff) / 255.0, ((rgb >> 8) & 0xff) / 255.0, (rgb & 0xff) / 255.0);
}

static void
rounded_rect(
	cairo_t *cr,
	gdouble  x,
	gdouble  y,
	gdouble  width,
	gdouble  height,
	gdouble  radius
){
	cairo_new_sub_path(cr);
	cairo_arc(cr, x + width - radius, y + radius, radius, -G_PI / 2, 0);
	cairo_arc(cr, x + width - radius, y + height - radius, radius, 0, G_PI / 2);
	cairo_arc(cr, x + radius, y + height - radius, radius, G_PI / 2, G_PI);
	cairo_arc(cr, x + radius, y + radius, radius, G_PI, 3 * G_PI / 2);
	cairo_close_path(cr);
}

/* The tile and the hexagon with its corners. */
static void
draw_mark(
	cairo_t *cr,
	gdouble  size
){
	/* the logo's colours, top to bottom */
	static const guint32 corner[6] = { 0xa8b4ff, 0x74c7ec, 0x74c7ec, 0xa8b4ff, 0xcba6f7, 0xcba6f7 };
	cairo_pattern_t *line;
	gdouble edge = MAX(1.0, size / 22.0);
	gdouble radius = size * 0.31;
	gdouble width = MAX(1.6, size * 0.085);
	gdouble dot = MAX(1.5, size * 0.085);
	gint i;

	rounded_rect(cr, edge / 2, edge / 2, size - edge, size - edge, size * 0.22);
	set_hex(cr, 0x1e1e2e);
	cairo_fill_preserve(cr);
	set_hex(cr, 0x7f84a8);
	cairo_set_line_width(cr, edge);
	cairo_stroke(cr);

	line = cairo_pattern_create_linear(0, size * 0.2, 0, size * 0.8);
	cairo_pattern_add_color_stop_rgb(line, 0, 0xcb / 255.0, 0xa6 / 255.0, 0xf7 / 255.0);
	cairo_pattern_add_color_stop_rgb(line, 1, 0x74 / 255.0, 0xc7 / 255.0, 0xec / 255.0);
	/* flat top, as in the logo */
	for (i = 0; i < 6; i++)
		cairo_line_to(cr, size / 2 + radius * cos(i * G_PI / 3), size / 2 + radius * sin(i * G_PI / 3));
	cairo_close_path(cr);
	cairo_set_source(cr, line);
	cairo_set_line_width(cr, width);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_stroke(cr);
	cairo_pattern_destroy(line);
	for (i = 0; i < 6; i++)
	{
		cairo_arc(cr, size / 2 + radius * cos(i * G_PI / 3), size / 2 + radius * sin(i * G_PI / 3), dot, 0, 2 * G_PI);
		set_hex(cr, corner[i]);
		cairo_fill(cr);
	}
}

/* @count in a badge at the lower right, as wide as its digits need. */
static void
draw_badge(
	cairo_t     *cr,
	gdouble      size,
	const gchar *count
){
	g_autoptr(PangoLayout) layout = pango_cairo_create_layout(cr);
	g_autoptr(PangoFontDescription) font = pango_font_description_from_string("Sans Bold");
	gdouble height = floor(size * 0.66);
	gdouble pad = strlen(count) > 2 ? MAX(1.0, size * 0.045) : MAX(1.5, size * 0.09);
	gdouble pixels = size * 0.62;
	gdouble width;
	PangoRectangle ink;

	pango_layout_set_text(layout, count, -1);
	/* three signs need narrow ones, where the font has them */
	if (strlen(count) > 2)
		pango_font_description_set_stretch(font, PANGO_STRETCH_CONDENSED);
	/* the largest digits the icon is wide enough for */
	for (;;)
	{
		pango_font_description_set_absolute_size(font, pixels * PANGO_SCALE);
		pango_layout_set_font_description(layout, font);
		pango_layout_get_pixel_extents(layout, &ink, NULL);
		if (ink.width + 2 * pad <= size || pixels < 6)
			break;
		pixels -= 0.5;
	}
	width = CLAMP(ceil(ink.width + 2 * pad), height, size);
	/* a dark gap keeps it apart from the hexagon (on the tile only) */
	rounded_rect(cr, size - width - 1, size - height - 1, width + 2, height + 2, height * 0.36);
	set_hex(cr, 0x1e1e2e);
	cairo_set_operator(cr, CAIRO_OPERATOR_ATOP);
	cairo_fill(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	rounded_rect(cr, size - width, size - height, width, height, height * 0.32);
	set_hex(cr, 0xd20f39);
	cairo_fill(cr);
	cairo_move_to(cr, floor(size - width + (width - ink.width) / 2.0 + 0.5) - ink.x,
	              floor(size - height + (height - ink.height) / 2.0 + 0.5) - ink.y);
	cairo_set_source_rgb(cr, 1, 1, 1);
	pango_cairo_show_layout(cr, layout);
}

/*
 * lattice_gtk_tray_icon_new:
 *
 * The icon with @count in it ("" for none) in every size, as
 * lattice_tray_set_icon() takes it.
 */
GVariant *
lattice_gtk_tray_icon_new(
	const gchar *count
){
	GVariantBuilder builder;
	guint i;

	g_variant_builder_init(&builder, G_VARIANT_TYPE("a(iiay)"));
	for (i = 0; i < G_N_ELEMENTS(sizes); i++)
	{
		cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sizes[i], sizes[i]);
		cairo_t *cr = cairo_create(surface);
		GVariant *pixmap;
		gint stride;

		draw_mark(cr, sizes[i]);
		if (count != NULL && *count != '\0')
			draw_badge(cr, sizes[i], count);
		cairo_surface_flush(surface);
		stride = cairo_image_surface_get_stride(surface);
		pixmap = lattice_tray_make_pixmap(cairo_image_surface_get_data(surface), (gsize)stride * (gsize)sizes[i],
		                                  sizes[i], sizes[i], stride);
		if (pixmap != NULL)
			g_variant_builder_add_value(&builder, pixmap);
		cairo_destroy(cr);
		cairo_surface_destroy(surface);
	}
	return g_variant_builder_end(&builder);
}
