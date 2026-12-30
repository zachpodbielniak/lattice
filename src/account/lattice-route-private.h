/* lattice-route-private.h - which way leads to the network
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ROUTE_PRIVATE_H
#define LATTICE_ROUTE_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-route-private.h is internal to liblattice."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/* whether nothing else tells about a change of the network here */
G_GNUC_INTERNAL gboolean
lattice_route_needed_internal(void);

G_GNUC_INTERNAL void
lattice_route_lookup_async_internal(
	gpointer            source,
	GAsyncReadyCallback callback,
	gpointer            user_data
);

G_GNUC_INTERNAL gchar *
lattice_route_lookup_finish_internal(
	GAsyncResult *result
);

/* tests: the answer from now on, on every system */
G_GNUC_INTERNAL void
lattice_route_set_test_internal(
	gboolean     on,
	const gchar *route
);

G_END_DECLS

#endif /* LATTICE_ROUTE_PRIVATE_H */
