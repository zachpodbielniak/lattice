/* lattice-follow.h - "stick to the bottom" logic for a transcript
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_FOLLOW_H
#define LATTICE_FOLLOW_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_FOLLOW_THRESHOLD:
 *
 * Default distance from the end, in the scroller's units (pixels in GTK,
 * rows in a terminal frontend should pass its own), within which the
 * reader still counts as at the bottom.
 */
#define LATTICE_FOLLOW_THRESHOLD (32.0)

/**
 * LATTICE_FOLLOW_WHEEL_LINES:
 *
 * Lines one notch of a mouse wheel scrolls in a terminal frontend at
 * `ui.scroll_speed` 100.
 */
#define LATTICE_FOLLOW_WHEEL_LINES (3)

/**
 * LATTICE_FOLLOW_WHEEL_MAX_ACCELERATION:
 *
 * The most quick turns of a wheel multiply a notch's distance by.
 */
#define LATTICE_FOLLOW_WHEEL_MAX_ACCELERATION (2.5)

#define LATTICE_TYPE_FOLLOW (lattice_follow_get_type ())

G_DECLARE_FINAL_TYPE(LatticeFollow, lattice_follow, LATTICE, FOLLOW, GObject)

gboolean
lattice_follow_is_at_bottom(
	gdouble value,
	gdouble page_size,
	gdouble upper,
	gdouble threshold
);

gdouble
lattice_follow_wheel_step(
	gdouble page_size,
	gint    speed_percent
);

gdouble
lattice_follow_wheel_acceleration(
	gdouble previous,
	gint64  since_last_us,
	gdouble notches
);

gdouble
lattice_follow_wheel_ease(
	gdouble remaining,
	gint64  elapsed_us
);

guint
lattice_follow_wheel_lines(
	gint speed_percent
);

LatticeFollow *
lattice_follow_new(void);

gboolean
lattice_follow_get_following(
	LatticeFollow *self
);

guint
lattice_follow_get_unseen(
	LatticeFollow *self
);

gboolean
lattice_follow_get_pill_visible(
	LatticeFollow *self
);

gdouble
lattice_follow_get_threshold(
	LatticeFollow *self
);

void
lattice_follow_set_threshold(
	LatticeFollow *self,
	gdouble        threshold
);

void
lattice_follow_user_scrolled(
	LatticeFollow *self,
	gdouble        value,
	gdouble        page_size,
	gdouble        upper
);

void
lattice_follow_leave_bottom(
	LatticeFollow *self
);

gboolean
lattice_follow_layout_changed(
	LatticeFollow *self,
	gdouble        value,
	gdouble        page_size,
	gdouble        upper
);

gboolean
lattice_follow_items_added(
	LatticeFollow *self,
	guint          n_items,
	gboolean       own
);

void
lattice_follow_jump_to_bottom(
	LatticeFollow *self
);

G_END_DECLS

#endif /* LATTICE_FOLLOW_H */
