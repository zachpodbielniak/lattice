/* lattice-lrg-chart.c - charts of a query or a widget
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeWidgetData of the chart kind: horizontal bars, bars, or lines over
 * labels.  The numbers and names are a query's or a plugin's: names are
 * plain text, cut to their place, and a number that is no number draws
 * nothing.
 */

#include "lattice-lrg-private.h"

#include <math.h>

/* A series' colour: the accent, then what else the theme has to tell apart. */
static GrlColor
series_color(
	LatticeLrgBackend *self,
	guint              series,
	gdouble            alpha
){
	const LatticeLrgPalette *p = &self->palette;
	const LatticeLrgRgb all[] = { p->highlight, p->success, p->warning, p->error, p->dim };

	return lattice_lrg_color(all[series % G_N_ELEMENTS(all)], alpha);
}

static gdouble
value_of(
	LatticeWidgetData *data,
	guint              series,
	guint              index
){
	gdouble v = lattice_widget_data_get_value(data, series, index);

	return isfinite(v) && v > 0.0 ? v : 0.0;
}

/* How tall a chart wants to be. */
gfloat
lattice_lrg_chart_height(
	LatticeWidgetData *data
){
	if (g_strcmp0(lattice_widget_data_get_chart_kind(data), "hbar") == 0)
		return CLAMP((gfloat)lattice_widget_data_get_n_labels(data) * 24.0f, 60.0f, 400.0f);
	return 190.0f;
}

void
lattice_lrg_paint_chart(
	LatticeLrgBackend *self,
	LrgPaintList      *list,
	LatticeWidgetData *data,
	gfloat             x,
	gfloat             y,
	gfloat             width,
	gfloat             height
){
	const gchar *kind = lattice_widget_data_get_chart_kind(data);
	guint n = lattice_widget_data_get_n_labels(data);
	guint n_series = lattice_widget_data_get_n_series(data);
	GrlColor fg = lattice_lrg_color(self->palette.text, 0.85);
	GrlColor dim = lattice_lrg_color(self->palette.dim, 1.0);
	GrlColor axis = lattice_lrg_color(self->palette.dim, 0.35);
	gdouble max = 0.0;
	guint s;
	guint i;

	for (s = 0; s < n_series; s++)
		for (i = 0; i < n; i++)
			max = MAX(max, value_of(data, s, i));
	if (n == 0 || n_series == 0 || max <= 0.0 || width < 40.0f || height < 30.0f)
	{
		lattice_lrg_paint_label(self, list, "Nothing to draw", x, y + 4.0f, width, 13.0f, LRG_FACE_REGULAR, &dim);
		return;
	}
	if (g_strcmp0(kind, "hbar") == 0)
	{
		gfloat row = height / (gfloat)n;
		gfloat names = MIN(width * 0.35f, 180.0f);
		gfloat bars = MAX(10.0f, width - names - 60.0f);

		for (i = 0; i < n; i++)
		{
			gfloat top = y + (gfloat)i * row;
			gfloat each = MAX(1.0f, (row - 6.0f) / (gfloat)n_series);
			g_autofree gchar *text = g_strdup_printf("%g", lattice_widget_data_get_value(data, 0, i));

			lattice_lrg_paint_label(self, list, lattice_widget_data_get_label(data, i), x, top + row * 0.5f - 8.0f, names - 8.0f,
			                        12.5f, LRG_FACE_REGULAR, &fg);
			for (s = 0; s < n_series; s++)
			{
				GrlColor c = series_color(self, s, 0.9);
				gfloat w = MAX(2.0f, (gfloat)(value_of(data, s, i) / max) * bars);

				lrg_paint_list_rect(list, x + names, top + 3.0f + (gfloat)s * each, w, MAX(1.0f, each - 1.0f),
				                    MIN(4.0f, each * 0.5f), &c);
			}
			lattice_lrg_paint_label(self, list, text, x + width - lattice_lrg_label_width(self, text, 12.0f, LRG_FACE_MONO),
			                        top + row * 0.5f - 7.5f, 56.0f, 12.0f, LRG_FACE_MONO, &dim);
		}
		return;
	}
	{
		gfloat plot = height - 24.0f;
		gfloat step = width / (gfloat)n;
		guint every = MAX(1u, (guint)ceilf(64.0f / step));
		gboolean line = g_strcmp0(kind, "line") == 0 || g_strcmp0(kind, "area") == 0;
		g_autofree gchar *top = g_strdup_printf("%g", max);

		lrg_paint_list_line(list, x, y + plot, x + width, y + plot, 1.0f, &axis);
		for (s = 0; s < n_series; s++)
		{
			GrlColor c = series_color(self, s, 0.95);
			gfloat before_x = 0.0f;
			gfloat before_y = 0.0f;

			for (i = 0; i < n; i++)
			{
				gfloat h = (gfloat)(value_of(data, s, i) / max) * (plot - 14.0f);
				gfloat cx = x + ((gfloat)i + 0.5f) * step;

				if (line)
				{
					if (i > 0)
						lrg_paint_list_line(list, before_x, before_y, cx, y + plot - h, 2.0f, &c);
					if (step > 8.0f || n == 1)
						lrg_paint_list_circle(list, cx, y + plot - h, 2.5f, &c);
					before_x = cx;
					before_y = y + plot - h;
				}
				else
				{
					/* two bars are bars, too, not two walls */
					gfloat all = MIN(step * 0.8f, 72.0f * (gfloat)n_series);
					gfloat each = MAX(1.0f, all / (gfloat)n_series);

					lrg_paint_list_rect(list, cx - all * 0.5f + (gfloat)s * each, y + plot - h, MAX(1.0f, each - 1.0f),
					                    MAX(1.0f, h), MIN(3.0f, each * 0.4f), &c);
				}
			}
		}
		for (i = 0; i < n; i += every)
			lattice_lrg_paint_label(self, list, lattice_widget_data_get_label(data, i), x + (gfloat)i * step + 2.0f, y + plot + 6.0f,
			                        step * (gfloat)every - 6.0f, 11.0f, LRG_FACE_REGULAR, &dim);
		lattice_lrg_paint_label(self, list, top, x + 2.0f, y - 2.0f, width, 11.0f, LRG_FACE_MONO, &dim);
	}
}
