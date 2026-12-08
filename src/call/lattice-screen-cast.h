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

G_END_DECLS

#endif /* LATTICE_SCREEN_CAST_H */
