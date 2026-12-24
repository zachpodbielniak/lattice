/* lattice-daemon.h - one lattice in the background, any number of clients
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DAEMON_H
#define LATTICE_DAEMON_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/lattice-app.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_DAEMON (lattice_daemon_get_type ())

G_DECLARE_FINAL_TYPE(LatticeDaemon, lattice_daemon, LATTICE, DAEMON, GObject)

LatticeDaemon *
lattice_daemon_new(
	LatticeApp *app
);

gboolean
lattice_daemon_start(
	LatticeDaemon  *self,
	GError        **error
);

void
lattice_daemon_shutdown(
	LatticeDaemon *self
);

const gchar *
lattice_daemon_get_socket_path(
	LatticeDaemon *self
);

guint
lattice_daemon_get_n_clients(
	LatticeDaemon *self
);

void
lattice_daemon_present(
	LatticeDaemon *self,
	const gchar   *account_id,
	const gchar   *room_id,
	const gchar   *activation_token
);

G_END_DECLS

#endif /* LATTICE_DAEMON_H */
