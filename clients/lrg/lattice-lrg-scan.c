/* lattice-lrg-scan.c - reading another device's QR code with the camera
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A page with what the camera sees, until there is a code in it.  The camera
 * opens with the page, which only the user's button opens, and closes with
 * it: found, waved away, or behind the lock.  clients/lattice-scan-client.c
 * has the camera, liblattice reads the code; what is in it goes to the page
 * that asked for it.  A picture of a code is a secret: the last one is
 * dropped with the page.
 */

#include "lattice-lrg-private.h"
#include "../lattice-scan-client.h"

#include <string.h>

/* Whether this build can; whether there is a camera is only known on trying. */
gboolean
lattice_lrg_scan_is_available(void)
{
#ifdef LATTICE_HAVE_GST
	return lattice_qr_can_decode();
#else
	return FALSE;
#endif
}

#ifdef LATTICE_HAVE_GST

typedef struct
{
	LatticeLrgForm    *form;       /* not counted */
	LatticeLrgForm    *about;      /* who asked */
	LatticeLrgScanned  scanned;
	LatticeScanner    *scanner;
	GBytes            *pixels;     /* RGBA */
	guint              width;
	guint              height;
	gchar             *why;
} Scan;

static void
drop_picture(
	Scan *s
){
	/* the texture's hold on it first: what is wiped must be the picture, not a copy */
	lattice_lrg_media_frames_clear(s->form->self, "scan");
	/* the code is in it */
	if (s->pixels != NULL)
	{
		gsize size = 0;
		gpointer data = g_bytes_unref_to_data(g_steal_pointer(&s->pixels), &size);

		memset(data, 0, size);
		g_free(data);
	}
}

static void
scan_free(
	gpointer data
){
	Scan *s = data;

	lattice_lrg_form_unref(s->about);
	g_free(s->why);
	g_free(s);
}

static void
scan_closed(
	LatticeLrgForm *form
){
	Scan *s = form->data;

	g_clear_pointer(&s->scanner, lattice_scanner_free);
	drop_picture(s);
}

static void
on_frame(
	GBytes   *gray,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	Scan *s = user_data;
	const guint8 *from = g_bytes_get_data(gray, NULL);
	guint8 *to = g_malloc((gsize)width * height * 4);
	guint x;
	guint y;

	for (y = 0; y < height; y++)
		for (x = 0; x < width; x++)
		{
			guint8 *pixel = to + ((gsize)y * width + x) * 4;

			pixel[0] = pixel[1] = pixel[2] = from[(gsize)y * stride + x];
			pixel[3] = 255;
		}
	drop_picture(s);
	s->pixels = g_bytes_new_take(to, (gsize)width * height * 4);
	s->width = width;
	s->height = height;
	lattice_lrg_wake(s->form->self);
}

static void
on_done(
	GBytes      *payload,
	const gchar *why,
	gpointer     user_data
){
	Scan *s = user_data;
	LatticeLrgForm *about = lattice_lrg_form_ref(s->about);
	LatticeLrgScanned scanned = s->scanned;

	drop_picture(s);
	if (payload == NULL)
	{
		s->why = g_strdup(why);
		lattice_lrg_form_update(s->form);
	}
	else
	{
		/* takes the camera and this with it */
		lattice_lrg_close_form(s->form);
		if (!about->closed)
			scanned(about, payload);
	}
	lattice_lrg_form_unref(about);
}

static void
scan_fill(
	LatticeLrgForm *form
){
	Scan *s = form->data;

	if (s->why != NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "why", s->why, NULL);
		return;
	}
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "Hold the other device's code in front of the camera.", NULL);
	lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "camera", NULL, NULL)->height = 420.0;
}

static void
scan_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	Scan *s = form->data;
	GrlColor black = lattice_lrg_color((LatticeLrgRgb){ 0, 0, 0 }, 1.0);
	GrlColor lit = lattice_lrg_color(self->palette.highlight, 0.9);
	GrlTexture *texture = s->pixels != NULL ? lattice_lrg_media_frame(self, "scan", s->pixels, s->width, s->height, s->width * 4) : NULL;
	gfloat height = 410.0f;
	gfloat side = 230.0f;
	gfloat left = x + (width - side) * 0.5f;
	gfloat top = y + (height - side) * 0.5f;
	guint i;

	(void)id;
	lrg_paint_list_rect(list, x, y, width, height, 14.0f, &black);
	if (texture != NULL)
	{
		gfloat fit = MIN(width / (gfloat)s->width, height / (gfloat)s->height);

		lrg_paint_list_image(list, texture, NULL, x + (width - (gfloat)s->width * fit) * 0.5f, y + (height - (gfloat)s->height * fit) * 0.5f,
		                     (gfloat)s->width * fit, (gfloat)s->height * fit, 10.0f, NULL);
	}
	/* the corners of where the code goes */
	for (i = 0; i < 4; i++)
	{
		gfloat cx = i % 2 == 0 ? left : left + side;
		gfloat cy = i < 2 ? top : top + side;
		gfloat dx = i % 2 == 0 ? 34.0f : -34.0f;
		gfloat dy = i < 2 ? 34.0f : -34.0f;

		lrg_paint_list_line(list, cx, cy, cx + dx, cy, 4.0f, &lit);
		lrg_paint_list_line(list, cx, cy, cx, cy + dy, 4.0f, &lit);
	}
}

static const LatticeLrgFormFuncs scan_funcs = { .name = "scan", .fill = scan_fill, .draw = scan_draw, .closed = scan_closed };

#endif

void
lattice_lrg_scan_close(
	LatticeLrgBackend *self
){
	guint i;

	for (i = self->forms != NULL ? self->forms->len : 0; i > 0; i--)
	{
		LatticeLrgForm *form = g_ptr_array_index(self->forms, i - 1);

		if (strcmp(form->funcs->name, "scan") == 0)
			lattice_lrg_close_form(form);
	}
}

/*
 * lattice_lrg_open_scan:
 *
 * Opens the camera over the page @about: only from its button.  @source is
 * NULL for it; tests name a generated picture.  What a code holds goes to
 * @scanned, unless @about closed meanwhile.
 */
void
lattice_lrg_open_scan(
	LatticeLrgForm    *about,
	const gchar       *source,
	LatticeLrgScanned  scanned
){
#ifdef LATTICE_HAVE_GST
	Scan *s = g_new0(Scan, 1);
	LatticeLrgForm *form;

	s->about = lattice_lrg_form_ref(about);
	s->scanned = scanned;
	form = lattice_lrg_open_form(about->self, &scan_funcs, "Scan their code", s, scan_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	s->form = form;
	s->scanner = lattice_scanner_new(source, on_frame, on_done, s);
#else
	(void)source;
	(void)scanned;
	lattice_lrg_form_say(about, "This build has no camera (GST=0): scan from a picture instead");
#endif
}
