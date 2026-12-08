/* lattice-homeserver.c - what a homeserver offers before signing in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The result of lattice_account_manager_probe_async(): the homeserver's
 * base URL after discovery, and which ways of signing in it advertises,
 * so a login screen offers exactly those (a password form, an SSO button,
 * an OIDC button).
 */

#include "lattice.h"
#include "account/lattice-account-private.h"

/**
 * LatticeHomeserver:
 *
 * A probed homeserver.
 */
struct _LatticeHomeserver
{
	GObject   parent_instance;

	gchar    *base_url;
	gchar    *server_name;
	gchar   **flows;
	gboolean  oidc;
	gchar    *account_management_uri;
};

G_DEFINE_FINAL_TYPE(LatticeHomeserver, lattice_homeserver, G_TYPE_OBJECT)

static void
lattice_homeserver_finalize(
	GObject *object
){
	LatticeHomeserver *self;

	self = LATTICE_HOMESERVER(object);
	g_free(self->base_url);
	g_free(self->server_name);
	g_strfreev(self->flows);
	g_free(self->account_management_uri);
	G_OBJECT_CLASS(lattice_homeserver_parent_class)->finalize(object);
}

static void
lattice_homeserver_class_init(
	LatticeHomeserverClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_homeserver_finalize;
}

static void
lattice_homeserver_init(
	LatticeHomeserver *self
){
	(void)self;
}

LatticeHomeserver *
lattice_homeserver_new_internal(
	const gchar         *base_url,
	const gchar         *server_name,
	const gchar * const *flows,
	gboolean             oidc,
	const gchar         *account_management_uri
){
	LatticeHomeserver *self;

	self = g_object_new(LATTICE_TYPE_HOMESERVER, NULL);
	self->base_url = g_strdup(base_url);
	self->server_name = g_strdup(server_name);
	self->flows = g_strdupv((gchar **)flows);
	if (self->flows == NULL)
		self->flows = g_new0(gchar *, 1);
	self->oidc = oidc;
	self->account_management_uri = g_strdup(account_management_uri);
	return self;
}

/**
 * lattice_homeserver_get_base_url:
 * @self: a #LatticeHomeserver
 *
 * Returns: (transfer none): the client-server API base URL
 */
const gchar *
lattice_homeserver_get_base_url(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), NULL);
	return self->base_url;
}

/**
 * lattice_homeserver_get_server_name:
 * @self: a #LatticeHomeserver
 *
 * Returns: (transfer none): the server name as entered or discovered
 */
const gchar *
lattice_homeserver_get_server_name(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), NULL);
	return self->server_name;
}

/**
 * lattice_homeserver_get_login_flows:
 * @self: a #LatticeHomeserver
 *
 * Returns: (transfer none) (array zero-terminated=1): the login types
 *   from `GET /login`, in the server's order
 */
const gchar * const *
lattice_homeserver_get_login_flows(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), NULL);
	return (const gchar * const *)self->flows;
}

/**
 * lattice_homeserver_supports_password:
 * @self: a #LatticeHomeserver
 *
 * Returns: whether `m.login.password` is offered
 */
gboolean
lattice_homeserver_supports_password(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), FALSE);
	return g_strv_contains((const gchar * const *)self->flows, "m.login.password");
}

/**
 * lattice_homeserver_supports_sso:
 * @self: a #LatticeHomeserver
 *
 * Returns: whether `m.login.sso` (with `m.login.token`) is offered
 */
gboolean
lattice_homeserver_supports_sso(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), FALSE);
	return g_strv_contains((const gchar * const *)self->flows, "m.login.sso");
}

/**
 * lattice_homeserver_supports_oidc:
 * @self: a #LatticeHomeserver
 *
 * Returns: whether the server publishes OAuth 2.0 metadata (next-gen
 *   auth, MSC2965 / MSC3861) usable with PKCE
 */
gboolean
lattice_homeserver_supports_oidc(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), FALSE);
	return self->oidc;
}

/**
 * lattice_homeserver_get_account_management_uri:
 * @self: a #LatticeHomeserver
 *
 * Returns: (transfer none) (nullable): the OIDC provider's account page
 */
const gchar *
lattice_homeserver_get_account_management_uri(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), NULL);
	return self->account_management_uri;
}
