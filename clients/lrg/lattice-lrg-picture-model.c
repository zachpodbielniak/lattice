/* lattice-lrg-picture-model.c - which frame, how large, and what is next
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The arithmetic of moving pictures and of the picture viewer.  Drawing is
 * in lattice-lrg-media.c and lattice-lrg-viewer.c.
 */

#include "lattice-lrg-models.h"

#include <math.h>
#include <string.h>

/* The most a picture is enlarged, in screen units per pixel */
#define MAX_ZOOM (16.0)

/*
 * lattice_lrg_animation_step:
 *
 * Moves on from @frame after @elapsed milliseconds, over as many frames as
 * that takes.  @left gets how long the frame now shown still has.  A long
 * pause (the row was off screen, the window hidden) goes on where it was
 * instead of racing through what was missed.
 */
guint
lattice_lrg_animation_step(
	LatticeAnimation *animation,
	guint             frame,
	guint64           elapsed,
	guint64          *left
){
	guint n = lattice_animation_get_n_frames(animation);
	guint64 total = MAX(lattice_animation_get_duration_ms(animation), 1);
	guint delay;

	frame = n > 0 ? frame % n : 0;
	if (elapsed > total)
		elapsed = lattice_animation_get_delay_ms(animation, frame);
	while ((delay = MAX(lattice_animation_get_delay_ms(animation, frame), 1u)) <= elapsed)
	{
		elapsed -= delay;
		frame = (frame + 1) % MAX(n, 1u);
	}
	*left = delay - elapsed;
	return frame;
}

/* Whether a picture plays now: ui.gif_autoplay and what the user did. */
gboolean
lattice_lrg_animation_wanted(
	LatticeGifAutoplay mode,
	gboolean           hovered,
	gboolean           clicked
){
	switch (mode)
	{
	case LATTICE_GIF_AUTOPLAY_ALWAYS:
		return TRUE;
	case LATTICE_GIF_AUTOPLAY_HOVER:
		return hovered;
	case LATTICE_GIF_AUTOPLAY_CLICK:
		return clicked;
	case LATTICE_GIF_AUTOPLAY_NEVER:
	default:
		return FALSE;
	}
}

/* ── the viewer ───────────────────────────────────────────────────────── */

/* The whole picture in the window, never enlarged. */
void
lattice_lrg_viewport_fit(
	LatticeLrgViewport *self,
	gdouble             picture_width,
	gdouble             picture_height,
	gdouble             width,
	gdouble             height
){
	self->picture_width = MAX(1.0, picture_width);
	self->picture_height = MAX(1.0, picture_height);
	self->width = MAX(1.0, width);
	self->height = MAX(1.0, height);
	self->fit = MIN(1.0, MIN(self->width / self->picture_width, self->height / self->picture_height));
	self->zoom = self->fit;
	self->x = 0.0;
	self->y = 0.0;
}

/* Keeps the picture from being lost: an axis that fits is centred, one
 * that does not covers the window. */
static void
settle(
	LatticeLrgViewport *self
){
	gdouble over_x = MAX(0.0, (self->picture_width * self->zoom - self->width) * 0.5);
	gdouble over_y = MAX(0.0, (self->picture_height * self->zoom - self->height) * 0.5);

	self->x = CLAMP(self->x, -over_x, over_x);
	self->y = CLAMP(self->y, -over_y, over_y);
}

/* The window changed: fitted stays fitted, anything else keeps its size. */
void
lattice_lrg_viewport_resize(
	LatticeLrgViewport *self,
	gdouble             width,
	gdouble             height
){
	gboolean fitted = fabs(self->zoom - self->fit) < 1e-9;

	if (width == self->width && height == self->height)
		return;
	self->width = MAX(1.0, width);
	self->height = MAX(1.0, height);
	self->fit = MIN(1.0, MIN(self->width / self->picture_width, self->height / self->picture_height));
	if (fitted)
		self->zoom = self->fit;
	settle(self);
}

/*
 * lattice_lrg_viewport_zoom:
 *
 * @factor times larger, with the point (@at_x, @at_y), measured from the
 * middle of the window, staying where it is.
 */
void
lattice_lrg_viewport_zoom(
	LatticeLrgViewport *self,
	gdouble             factor,
	gdouble             at_x,
	gdouble             at_y
){
	gdouble zoom = CLAMP(self->zoom * factor, MIN(self->fit, 1.0) * 0.5, MAX_ZOOM);
	gdouble ratio = zoom / self->zoom;

	self->x = at_x - (at_x - self->x) * ratio;
	self->y = at_y - (at_y - self->y) * ratio;
	self->zoom = zoom;
	settle(self);
}

void
lattice_lrg_viewport_pan(
	LatticeLrgViewport *self,
	gdouble             dx,
	gdouble             dy
){
	self->x += dx;
	self->y += dy;
	settle(self);
}

/* Whether the viewer can show this message. */
gboolean
lattice_lrg_is_picture(
	LatticeTimelineItem *item
){
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);
	const gchar *mxc = lattice_timeline_item_get_media_mxc(item);

	return (kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) &&
	       mxc != NULL && g_str_has_prefix(mxc, "mxc://");
}

/*
 * lattice_lrg_next_picture:
 *
 * The picture before (@step -1) or after (@step 1) the message @key, or -1
 * at the end.
 */
gint
lattice_lrg_next_picture(
	GListModel  *timeline,
	const gchar *key,
	gint         step
){
	gint n = (gint)g_list_model_get_n_items(timeline);
	gint at = lattice_timeline_cursor_find(timeline, key);

	if (at < 0)
		return -1;
	for (at += step; at >= 0 && at < n; at += step)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, (guint)at);

		if (lattice_lrg_is_picture(item))
			return at;
	}
	return -1;
}
