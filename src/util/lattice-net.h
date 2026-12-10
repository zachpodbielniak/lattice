/* lattice-net.h - address checks for local listeners (loopback, Host)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_NET_H
#define LATTICE_NET_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_NET_MAX_HOST:
 *
 * Longest `Host` header value lattice_net_host_is_allowed() reads, in
 * bytes; a longer one is refused.
 */
#define LATTICE_NET_MAX_HOST (255)

gboolean
lattice_net_address_is_loopback(
	const gchar *address
);

gboolean
lattice_net_address_is_wildcard(
	const gchar *address
);

gboolean
lattice_net_host_is_allowed(
	const gchar *host,
	const gchar *listen_address,
	guint        port
);

gchar *
lattice_net_format_origin(
	const gchar *address,
	guint        port
);

gchar *
lattice_net_new_private_host(
	GError **error
);

gboolean
lattice_net_host_is_name(
	const gchar *host,
	const gchar *name,
	guint        port
);

G_END_DECLS

#endif /* LATTICE_NET_H */
