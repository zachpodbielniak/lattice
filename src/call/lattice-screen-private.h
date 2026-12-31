/* lattice-screen-private.h - the pictures of an Android screen, inside liblattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCREEN_PRIVATE_H
#define LATTICE_SCREEN_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-screen-private.h is internal to liblattice."
#endif

#include <glib.h>

G_BEGIN_DECLS

/* whether a frontend said how to ask Android (lattice-screen-cast.c) */
G_GNUC_INTERNAL gboolean lattice_screen_cast_has_phone_internal(void);

/* Where Android's capture puts its pictures (lattice-screen-android.c).
 * Main thread only.  Elsewhere nothing is behind them. */

/* a new place, for a screen of this size; both become the pictures' size.
 * Returns the ANativeWindow */
G_GNUC_INTERNAL gpointer lattice_screen_feed_open_internal(gint *width, gint *height, GError **error);

/* the capture writes into the newest place now: the one before can go */
G_GNUC_INTERNAL void lattice_screen_feed_forget_internal(void);

G_GNUC_INTERNAL void lattice_screen_feed_close_internal(void);

G_END_DECLS

#endif /* LATTICE_SCREEN_PRIVATE_H */
