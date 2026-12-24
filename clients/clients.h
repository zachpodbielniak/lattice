/* clients.h - constructors for the frontends compiled into `lattice`
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Private to the binary: each backend is a LatticeBackend subclass whose
 * only job is presentation.
 */

#ifndef LATTICE_CLIENTS_H
#define LATTICE_CLIENTS_H

#include <lattice.h>

G_BEGIN_DECLS

#ifdef LATTICE_HAVE_GTK
LatticeBackend *
lattice_gtk_backend_new(void);
#endif

#ifdef LATTICE_HAVE_TUI
LatticeBackend *
lattice_tui_backend_new(void);
#endif

#ifdef LATTICE_HAVE_WEB
LatticeBackend *
lattice_web_backend_new(void);
#endif

/* `lattice daemon ...` (lattice-daemon-main.c) */
int
lattice_daemon_main(
	int    argc,
	char **argv
);

/* The command line that runs a daemon with this configuration. */
gchar **
lattice_daemon_command(
	const gchar *config
);

#ifdef LATTICE_HAVE_LRG
LatticeBackend *
lattice_lrg_backend_new(void);
#endif

G_END_DECLS

#endif /* LATTICE_CLIENTS_H */
