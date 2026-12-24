/* lattice-daemon-client.h - being a client of the lattice daemon
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DAEMON_CLIENT_H
#define LATTICE_DAEMON_CLIENT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/lattice-app.h"

G_BEGIN_DECLS

/**
 * LATTICE_DAEMON_START_TIMEOUT_MS:
 *
 * How long a client waits for the daemon it started to answer.
 */
#define LATTICE_DAEMON_START_TIMEOUT_MS (10000)

/**
 * LatticeDaemonClientFlags:
 * @LATTICE_DAEMON_CLIENT_NONE: nothing special
 * @LATTICE_DAEMON_CLIENT_START: start a daemon when none runs
 * @LATTICE_DAEMON_CLIENT_WINDOW: this client has a window and shows it on
 *   #LatticeDaemonClient::show-window
 *
 * How a client connects.
 */
typedef enum /*< flags >*/
{
	LATTICE_DAEMON_CLIENT_NONE   = 0,
	LATTICE_DAEMON_CLIENT_START  = 1 << 0,
	LATTICE_DAEMON_CLIENT_WINDOW = 1 << 1
} LatticeDaemonClientFlags;

GType
lattice_daemon_client_flags_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_DAEMON_CLIENT_FLAGS (lattice_daemon_client_flags_get_type ())

#define LATTICE_TYPE_DAEMON_CLIENT (lattice_daemon_client_get_type ())

G_DECLARE_FINAL_TYPE(LatticeDaemonClient, lattice_daemon_client, LATTICE, DAEMON_CLIENT, GObject)

LatticeDaemonClient *
lattice_daemon_client_attach(
	LatticeApp                *app,
	const gchar               *name,
	LatticeDaemonClientFlags   flags,
	const gchar * const       *daemon_argv,
	GError                   **error
);

LatticeDaemonClient *
lattice_daemon_client_attach_accounts(
	LatticeAccountManager     *manager,
	const gchar               *name,
	LatticeDaemonClientFlags   flags,
	const gchar * const       *daemon_argv,
	GError                   **error
);

gboolean
lattice_daemon_client_get_connected(
	LatticeDaemonClient *self
);

gboolean
lattice_daemon_client_stop_sync(
	const gchar  *data_dir,
	gboolean      restart,
	GError      **error
);

gchar *
lattice_daemon_client_describe_status(
	const gchar *status
);

gchar *
lattice_daemon_client_call_sync(
	const gchar  *data_dir,
	const gchar  *method,
	const gchar  *params,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_DAEMON_CLIENT_H */
