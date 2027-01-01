/* lattice-screen-cast.h - choosing a screen to share through the XDG ScreenCast portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCREEN_CAST_H
#define LATTICE_SCREEN_CAST_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_SCREEN_CAST (lattice_screen_cast_get_type ())

G_DECLARE_FINAL_TYPE(LatticeScreenCast, lattice_screen_cast, LATTICE, SCREEN_CAST, GObject)

LatticeScreenCast *
lattice_screen_cast_new(void);

void
lattice_screen_cast_start_async(
	LatticeScreenCast   *self,
	const gchar         *parent_window,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_screen_cast_start_finish(
	LatticeScreenCast  *self,
	GAsyncResult       *result,
	GError            **error
);

gboolean
lattice_screen_cast_get_active(
	LatticeScreenCast *self
);

gint
lattice_screen_cast_get_fd(
	LatticeScreenCast *self
);

guint
lattice_screen_cast_get_node_id(
	LatticeScreenCast *self
);

void
lattice_screen_cast_stop(
	LatticeScreenCast *self
);

/**
 * LatticeScreenPhoneAsk: (skip)
 * @user_data: the frontend's
 * @error: return location for a #GError
 *
 * Shows Android's question whether lattice may see the screen.
 *
 * Returns: %TRUE when an answer will come to lattice_screen_cast_phone_event()
 */
typedef gboolean (*LatticeScreenPhoneAsk)(gpointer user_data, GError **error);

/**
 * LatticeScreenPhoneShow: (skip)
 * @window: the `ANativeWindow` the pictures go to
 * @width: their width
 * @height: their height
 * @user_data: the frontend's
 * @error: return location for a #GError
 *
 * Returns: %FALSE when the capture is over
 */
typedef gboolean (*LatticeScreenPhoneShow)(gpointer window, gint width, gint height, gpointer user_data, GError **error);

/**
 * LatticeScreenPhoneStop: (skip)
 * @user_data: the frontend's
 *
 * Ends the capture, or takes the question back.  No event comes after it.
 */
typedef void (*LatticeScreenPhoneStop)(gpointer user_data);

/**
 * LatticeScreenPhoneEvent:
 * @LATTICE_SCREEN_PHONE_READY: the user allowed it
 * @LATTICE_SCREEN_PHONE_REFUSED: the user did not
 * @LATTICE_SCREEN_PHONE_RESIZED: the screen has another size now
 * @LATTICE_SCREEN_PHONE_ENDED: the user or Android ended it
 *
 * What Android says about the capture of the screen.
 *
 * Since: 0.74.0
 */
typedef enum
{
	LATTICE_SCREEN_PHONE_READY,
	LATTICE_SCREEN_PHONE_REFUSED,
	LATTICE_SCREEN_PHONE_RESIZED,
	LATTICE_SCREEN_PHONE_ENDED
} LatticeScreenPhoneEvent;

void
lattice_screen_cast_set_phone(
	LatticeScreenPhoneAsk  ask,
	LatticeScreenPhoneShow show,
	LatticeScreenPhoneStop stop,
	gpointer               user_data
);

void
lattice_screen_cast_phone_event(
	LatticeScreenPhoneEvent event,
	gint                    width,
	gint                    height
);

G_END_DECLS

#endif /* LATTICE_SCREEN_CAST_H */
