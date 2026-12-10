/* lattice-gtk-chart.c - charts of widget data, drawn with cairo
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One drawing for every chart lattice shows: a chart widget's data
 * (LatticeWidgetData of kind CHART) and the query pane's chart (a search
 * result made into the same data).  Bars (vertical), hbars (horizontal,
 * with their labels beside them) and lines, up to eight series in the
 * accent colour and lighter or darker steps of it, labels in the text
 * colour, numbers scaled to the largest value.
 *
 * Labels are plain text drawn with Pango (never markup): they come from
 * a query or a plugin.
 */

#include "lattice-gtk-private.h"

#include <math.h>

/* the colour of series @s: the accent, then steps around it */
static void
series_colour(
	GtkWidget *widget,
	guint      s,
	GdkRGBA   *out
){
	static const gdouble shades[] = { 1.0, 0.65, 1.35, 0.45, 1.6, 0.8, 1.2, 0.3 };
	GdkRGBA accent = { 0.21, 0.52, 0.89, 1.0 };
	gdouble f = shades[s % G_N_ELEMENTS(shades)];

	(void)widget;
	out->red = (gfloat)CLAMP(accent.red * f, 0.0, 1.0);
	out->green = (gfloat)CLAMP(accent.green * f, 0.0, 1.0);
	out->blue = (gfloat)CLAMP(accent.blue * f, 0.0, 1.0);
	out->alpha = 0.9f;
}

/* plain text at (@x, @y), cut to @max_width with … */
static void
draw_text(
	GtkWidget   *widget,
	cairo_t     *cr,
	const gchar *text,
	gdouble      x,
	gdouble      y,
	gint         max_width,
	gboolean     right
){
	g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(widget, text != NULL ? text : "");
	gint w;
	gint h;

	pango_layout_set_width(layout, MAX(max_width, 1) * PANGO_SCALE);
	pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
	pango_layout_get_pixel_size(layout, &w, &h);
	cairo_move_to(cr, right ? x - w : x, y - h / 2.0);
	pango_cairo_show_layout(cr, layout);
}

/* the largest value of every series (0 when none is positive) */
static gdouble
largest(
	LatticeWidgetData *data
){
	guint n_series = lattice_widget_data_get_n_series(data);
	guint n = lattice_widget_data_get_n_labels(data);
	gdouble max = 0;
	guint s;
	guint i;

	for (s = 0; s < n_series; s++)
		for (i = 0; i < n; i++)
			max = MAX(max, lattice_widget_data_get_value(data, s, i));
	return max;
}

/*
 * lattice_gtk_chart_draw:
 *
 * Draws @data (a chart) into @cr, @width x @height, for @widget (its
 * colour and font).  Does nothing for other kinds or an empty chart.
 */
void
lattice_gtk_chart_draw(
	GtkWidget         *widget,
	cairo_t           *cr,
	gint               width,
	gint               height,
	LatticeWidgetData *data
){
	const gchar *kind;
	GdkRGBA text;
	GdkRGBA colour;
	gdouble max;
	guint n;
	guint n_series;
	guint s;
	guint i;

	if (data == NULL || lattice_widget_data_get_kind(data) != LATTICE_WIDGET_DATA_CHART)
		return;
	n = lattice_widget_data_get_n_labels(data);
	n_series = lattice_widget_data_get_n_series(data);
	max = largest(data);
	if (n == 0 || n_series == 0 || max <= 0 || width < 20 || height < 20)
		return;
	kind = lattice_widget_data_get_chart_kind(data);
	gtk_widget_get_color(widget, &text);

	if (g_strcmp0(kind, "hbar") == 0)
	{
		/* one row per label: the label, the bars, the value */
		gdouble row = (gdouble)height / n;
		gdouble label_w = MIN(width * 0.35, 160.0);
		gdouble bars_w = width - label_w - 56;

		for (i = 0; i < n; i++)
		{
			gdouble top = i * row;
			gdouble each = MAX((row - 4) / n_series, 1.0);
			g_autofree gchar *value = NULL;

			cairo_set_source_rgba(cr, text.red, text.green, text.blue, 0.85);
			draw_text(widget, cr, lattice_widget_data_get_label(data, i), 0, top + row / 2, (gint)label_w - 6,
			          FALSE);
			for (s = 0; s < n_series; s++)
			{
				gdouble v = lattice_widget_data_get_value(data, s, i);

				series_colour(widget, s, &colour);
				gdk_cairo_set_source_rgba(cr, &colour);
				cairo_rectangle(cr, label_w, top + 2 + s * each, MAX(v / max * bars_w, 1.0), MAX(each - 1, 1.0));
				cairo_fill(cr);
			}
			value = g_strdup_printf("%g", lattice_widget_data_get_value(data, 0, i));
			cairo_set_source_rgba(cr, text.red, text.green, text.blue, 0.7);
			draw_text(widget, cr, value, width, top + row / 2, 52, TRUE);
		}
		return;
	}

	{
		/* bars or lines over the labels, with a label row at the bottom */
		gdouble plot_h = height - 22;
		gdouble slot = (gdouble)(width - 8) / n;

		cairo_set_source_rgba(cr, text.red, text.green, text.blue, 0.2);
		cairo_rectangle(cr, 4, plot_h, width - 8, 1);
		cairo_fill(cr);
		for (s = 0; s < n_series; s++)
		{
			series_colour(widget, s, &colour);
			gdk_cairo_set_source_rgba(cr, &colour);
			if (g_strcmp0(kind, "line") == 0)
			{
				cairo_set_line_width(cr, 2.0);
				for (i = 0; i < n; i++)
				{
					gdouble x = 4 + i * slot + slot / 2;
					gdouble y = plot_h - lattice_widget_data_get_value(data, s, i) / max * (plot_h - 6);

					if (i == 0)
						cairo_move_to(cr, x, y);
					else
						cairo_line_to(cr, x, y);
				}
				cairo_stroke(cr);
				for (i = 0; i < n && slot >= 6; i++)
				{
					gdouble x = 4 + i * slot + slot / 2;
					gdouble y = plot_h - lattice_widget_data_get_value(data, s, i) / max * (plot_h - 6);

					cairo_arc(cr, x, y, 2.5, 0, 2 * G_PI);
					cairo_fill(cr);
				}
			}
			else
			{
				gdouble each = MAX((slot - 2) / n_series, 1.0);

				for (i = 0; i < n; i++)
				{
					gdouble h = lattice_widget_data_get_value(data, s, i) / max * (plot_h - 6);

					cairo_rectangle(cr, 4 + i * slot + 1 + s * each, plot_h - h, MAX(each - 1, 1.0), h);
				}
				cairo_fill(cr);
			}
		}
		/* labels under the slots that have room for one */
		cairo_set_source_rgba(cr, text.red, text.green, text.blue, 0.75);
		for (i = 0; i < n; i++)
		{
			guint step = slot >= 48 ? 1 : (guint)ceil(48.0 / MAX(slot, 1.0));

			if (i % step == 0)
				draw_text(widget, cr, lattice_widget_data_get_label(data, i), 4 + i * slot, height - 10,
				          (gint)(slot * step) - 2, FALSE);
		}
	}
}

static void
on_draw(
	GtkDrawingArea *area,
	cairo_t        *cr,
	gint            width,
	gint            height,
	gpointer        user_data
){
	lattice_gtk_chart_draw(GTK_WIDGET(area), cr, width, height, user_data);
}

/*
 * lattice_gtk_chart_new:
 *
 * A drawing area showing @data (a chart), keeping a reference to it.
 */
GtkWidget *
lattice_gtk_chart_new(
	LatticeWidgetData *data
){
	GtkWidget *area = gtk_drawing_area_new();
	guint n = lattice_widget_data_get_n_labels(data);

	gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(area), on_draw, g_object_ref(data), g_object_unref);
	gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(area),
	                                    g_strcmp0(lattice_widget_data_get_chart_kind(data), "hbar") == 0
	                                    ? (gint)CLAMP(n * 22, 60, 400) : 120);
	gtk_widget_set_hexpand(area, TRUE);
	gtk_widget_set_vexpand(area, TRUE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(area), GTK_ACCESSIBLE_PROPERTY_LABEL, "Chart", -1);
	return area;
}
