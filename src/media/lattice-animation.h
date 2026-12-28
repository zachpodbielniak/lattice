/* lattice-animation.h - animated images (GIF, animated WebP, APNG) decoded for display
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ANIMATION_H
#define LATTICE_ANIMATION_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "config/lattice-config.h"

G_BEGIN_DECLS

/**
 * LATTICE_ANIMATION_MAX_FRAMES:
 *
 * The most frames lattice_media_decode_animation() keeps; an image with
 * more is refused (%LATTICE_ERROR_TOO_LARGE), never cut short.
 */
#define LATTICE_ANIMATION_MAX_FRAMES (500)

/**
 * LATTICE_ANIMATION_MAX_BYTES:
 *
 * The most decoded pixel memory (every frame, RGBA, at the size it is
 * drawn) one animation may take (64 MiB); more is refused
 * (%LATTICE_ERROR_TOO_LARGE).
 */
#define LATTICE_ANIMATION_MAX_BYTES (G_GINT64_CONSTANT(64) * 1024 * 1024)

/**
 * LATTICE_ANIMATION_MIN_DELAY_MS:
 *
 * The shortest time a frame is shown, in milliseconds.  Shorter (or zero)
 * delays are raised to it, as browsers do, so a hostile image cannot ask
 * for a frame every millisecond.
 */
#define LATTICE_ANIMATION_MIN_DELAY_MS (20)

/**
 * LatticeGifAutoplay:
 * @LATTICE_GIF_AUTOPLAY_ALWAYS: animated images play on their own, looping
 * @LATTICE_GIF_AUTOPLAY_HOVER: they play while the pointer is over them
 * @LATTICE_GIF_AUTOPLAY_CLICK: they show a play badge and play on a click
 * @LATTICE_GIF_AUTOPLAY_NEVER: only the first frame is shown
 *
 * How animated images in the timeline play (`ui.gif_autoplay`).
 * Append-only.
 */
typedef enum
{
	LATTICE_GIF_AUTOPLAY_ALWAYS,
	LATTICE_GIF_AUTOPLAY_HOVER,
	LATTICE_GIF_AUTOPLAY_CLICK,
	LATTICE_GIF_AUTOPLAY_NEVER
} LatticeGifAutoplay;

GType
lattice_gif_autoplay_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_GIF_AUTOPLAY (lattice_gif_autoplay_get_type ())

#define LATTICE_TYPE_ANIMATION (lattice_animation_get_type ())

G_DECLARE_FINAL_TYPE(LatticeAnimation, lattice_animation, LATTICE, ANIMATION, GObject)

guint
lattice_animation_get_n_frames(
	LatticeAnimation *self
);

guint
lattice_animation_get_width(
	LatticeAnimation *self
);

guint
lattice_animation_get_height(
	LatticeAnimation *self
);

GBytes *
lattice_animation_get_frame(
	LatticeAnimation *self,
	guint             index
);

guint
lattice_animation_get_delay_ms(
	LatticeAnimation *self,
	guint             index
);

guint64
lattice_animation_get_duration_ms(
	LatticeAnimation *self
);

gboolean
lattice_animation_is_animated(
	LatticeAnimation *self
);

gboolean
lattice_media_run_loader(
	gint    argc,
	gchar **argv,
	gint   *status
);

gboolean
lattice_media_can_decode_animation(void);

gboolean
lattice_media_can_animate_in_room(
	LatticeConfig *config,
	gboolean       encrypted
);

gboolean
lattice_media_is_animatable_mime(
	const gchar *mimetype
);

LatticeAnimation *
lattice_media_decode_animation(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	GError **error
);

void
lattice_media_decode_animation_async(
	GBytes              *data,
	guint                max_width,
	guint                max_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeAnimation *
lattice_media_decode_animation_finish(
	GAsyncResult  *result,
	GError       **error
);

LatticeGifAutoplay
lattice_media_gif_autoplay_effective(
	LatticeConfig *config,
	gboolean       desktop_animations
);

G_END_DECLS

#endif /* LATTICE_ANIMATION_H */
