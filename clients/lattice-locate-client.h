/* lattice-locate-client.h - where this computer is, from the desktop's location portal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_LOCATE_CLIENT_H
#define LATTICE_LOCATE_CLIENT_H

#include <lattice.h>

G_BEGIN_DECLS

typedef struct _LatticeLocator LatticeLocator;

/* There is a portal that can be asked. */
typedef void (*LatticeLocatorReady)(gpointer user_data);

/* The end of one lattice_locator_ask(): "52.516300, 13.377700", or NULL when nobody knows. */
typedef void (*LatticeLocatorDone)(const gchar *coordinates, gpointer user_data);

/*
 * lattice_locator_new:
 *
 * Looks for a location portal that runs already; it is never started for
 * this.  @ready says that there is one.  Neither callback is called from
 * here, nor after lattice_locator_free().  @bus is NULL for the session bus;
 * tests give their own.
 */
LatticeLocator *
lattice_locator_new(
	GDBusConnection     *bus,
	LatticeLocatorReady  ready,
	LatticeLocatorDone   done,
	gpointer             user_data
);

/* Whether it can be asked now: there is a portal, and it is not being asked. */
gboolean
lattice_locator_can_ask(
	LatticeLocator *self
);

/*
 * lattice_locator_ask:
 *
 * Asks once, only ever from the user's own button: the portal may ask the
 * user in turn.  The first answer ends it.
 */
void
lattice_locator_ask(
	LatticeLocator *self
);

void
lattice_locator_free(
	LatticeLocator *self
);

G_END_DECLS

#endif /* LATTICE_LOCATE_CLIENT_H */
