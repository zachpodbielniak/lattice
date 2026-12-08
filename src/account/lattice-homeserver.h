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

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_HOMESERVER_MAX_IDPS:
 * The most SSO identity providers kept from a homeserver's login flows.
 */
#define LATTICE_HOMESERVER_MAX_IDPS (32)

#define LATTICE_TYPE_IDENTITY_PROVIDER (lattice_identity_provider_get_type ())

G_DECLARE_FINAL_TYPE(LatticeIdentityProvider, lattice_identity_provider, LATTICE, IDENTITY_PROVIDER, GObject)

const gchar *
lattice_identity_provider_get_id(
	LatticeIdentityProvider *self
);

const gchar *
lattice_identity_provider_get_name(
	LatticeIdentityProvider *self
);

const gchar *
lattice_identity_provider_get_brand(
	LatticeIdentityProvider *self
);

const gchar *
lattice_identity_provider_get_icon_mxc(
	LatticeIdentityProvider *self
);

GListModel *
lattice_identity_providers_parse(
	const gchar *login_flows_json
);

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

gboolean
lattice_homeserver_supports_qr_login(
	LatticeHomeserver *self
);

GListModel *
lattice_homeserver_get_identity_providers(
	LatticeHomeserver *self
);

const gchar *
lattice_homeserver_get_account_management_uri(
	LatticeHomeserver *self
);

G_END_DECLS

#endif /* LATTICE_HOMESERVER_H */
