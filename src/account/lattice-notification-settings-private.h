/* lattice-notification-settings-private.h - internal constructor of the notification settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_NOTIFICATION_SETTINGS_PRIVATE_H
#define LATTICE_NOTIFICATION_SETTINGS_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-notification-settings-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL LatticeNotificationSettings *
lattice_notification_settings_new_internal(
	MatrixClient *client
);

G_GNUC_INTERNAL void
lattice_notification_settings_unbind_internal(
	LatticeNotificationSettings *self
);

G_END_DECLS

#endif /* LATTICE_NOTIFICATION_SETTINGS_PRIVATE_H */
