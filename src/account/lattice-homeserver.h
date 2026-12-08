/* lattice-homeserver.h - what a homeserver offers before signing in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_HOMESERVER_H
#define LATTICE_HOMESERVER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

#define LATTICE_TYPE_HOMESERVER (lattice_homeserver_get_type ())

G_DECLARE_FINAL_TYPE(LatticeHomeserver, lattice_homeserver, LATTICE, HOMESERVER, GObject)

const gchar *
lattice_homeserver_get_base_url(
	LatticeHomeserver *self
);

const gchar *
lattice_homeserver_get_server_name(
	LatticeHomeserver *self
);

const gchar * const *
lattice_homeserver_get_login_flows(
	LatticeHomeserver *self
);

gboolean
lattice_homeserver_supports_password(
	LatticeHomeserver *self
);

gboolean
lattice_homeserver_supports_sso(
	LatticeHomeserver *self
);

gboolean
lattice_homeserver_supports_oidc(
	LatticeHomeserver *self
);

const gchar *
lattice_homeserver_get_account_management_uri(
	LatticeHomeserver *self
);

G_END_DECLS

#endif /* LATTICE_HOMESERVER_H */
