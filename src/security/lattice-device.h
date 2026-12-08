/* lattice-device.h - one session (device) of a Matrix user
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DEVICE_H
#define LATTICE_DEVICE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_DEVICE (lattice_device_get_type ())

G_DECLARE_FINAL_TYPE(LatticeDevice, lattice_device, LATTICE, DEVICE, GObject)

const gchar *
lattice_device_get_user_id(
	LatticeDevice *self
);

const gchar *
lattice_device_get_device_id(
	LatticeDevice *self
);

const gchar *
lattice_device_get_display_name(
	LatticeDevice *self
);

gchar *
lattice_device_dup_label(
	LatticeDevice *self
);

gint64
lattice_device_get_last_seen(
	LatticeDevice *self
);

gboolean
lattice_device_get_verified(
	LatticeDevice *self
);

gboolean
lattice_device_get_locally_verified(
	LatticeDevice *self
);

gboolean
lattice_device_get_blocked(
	LatticeDevice *self
);

gboolean
lattice_device_get_is_current(
	LatticeDevice *self
);

gboolean
lattice_device_get_has_keys(
	LatticeDevice *self
);

const gchar *
lattice_device_get_fingerprint(
	LatticeDevice *self
);

G_END_DECLS

#endif /* LATTICE_DEVICE_H */
