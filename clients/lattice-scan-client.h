/* lattice-scan-client.h - reading a QR code with the camera, shared by the windowed frontends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SCAN_CLIENT_H
#define LATTICE_SCAN_CLIENT_H

#include <lattice.h>

G_BEGIN_DECLS

typedef struct _LatticeScanner LatticeScanner;

/* The newest picture of the camera: 8 bits of grey, @stride bytes a row. */
typedef void (*LatticeScanFrame)(GBytes *gray, guint width, guint height, guint stride, gpointer user_data);

/* The end of it, once: what the code holds, or NULL and why (to show). */
typedef void (*LatticeScanDone)(GBytes *payload, const gchar *why, gpointer user_data);

/*
 * lattice_scanner_new:
 *
 * Opens the camera: only ever from the user's own button.  @source is NULL
 * for it; tests name a generated picture.  It opens on a thread of its own:
 * a failure comes through @done like everything else.  Neither callback is
 * called from here, nor after lattice_scanner_free(); with @done the camera
 * closes.
 */
LatticeScanner *
lattice_scanner_new(
	const gchar      *source,
	LatticeScanFrame  frame,
	LatticeScanDone   done,
	gpointer          user_data
);

/* Closes the camera, whatever it is doing, without waiting for it. */
void
lattice_scanner_free(
	LatticeScanner *self
);

G_END_DECLS

#endif /* LATTICE_SCAN_CLIENT_H */
