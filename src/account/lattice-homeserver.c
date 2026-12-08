/* lattice-homeserver.c - what a homeserver offers before signing in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The result of lattice_account_manager_probe_async(): the homeserver's
 * base URL after discovery, and which ways of signing in it advertises,
 * so a login screen offers exactly those (a password form, an SSO button
 * or one per identity provider, an OIDC button).
 *
 * Identity providers come from the `identity_providers` of the
 * `m.login.sso` flow (GET /login, read by matrix-glib's
 * matrix_login_flows_fetch_async(), which validates them first; lattice
 * applies its own rules on top), which is untrusted input: ids must be
 * short printable ASCII (they end up in a URL path, escaped by
 * matrix-glib), names and brands are cleaned plain text, icons are kept
 * only as `mxc://` (never fetched from http(s)), and at most
 * LATTICE_HOMESERVER_MAX_IDPS are kept.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "render/lattice-rich-text-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* ── LatticeIdentityProvider ─────────────────────────────────────────── */

/**
 * LatticeIdentityProvider:
 *
 * One SSO identity provider a homeserver offers ("Sign in with GitLab").
 */
struct _LatticeIdentityProvider
{
	GObject  parent_instance;

	gchar   *id;
	gchar   *name;
	gchar   *brand;
	gchar   *icon_mxc;
};

G_DEFINE_FINAL_TYPE(LatticeIdentityProvider, lattice_identity_provider, G_TYPE_OBJECT)

static void
lattice_identity_provider_finalize(
	GObject *object
){
	LatticeIdentityProvider *self;

	self = LATTICE_IDENTITY_PROVIDER(object);
	g_free(self->id);
	g_free(self->name);
	g_free(self->brand);
	g_free(self->icon_mxc);
	G_OBJECT_CLASS(lattice_identity_provider_parent_class)->finalize(object);
}

static void
lattice_identity_provider_class_init(
	LatticeIdentityProviderClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_identity_provider_finalize;
}

static void
lattice_identity_provider_init(
	LatticeIdentityProvider *self
){
}

/* Cleaned plain text, at most @max characters; NULL for empty. */
static gchar *
clean_text(
	const gchar *text,
	glong        max
){
	g_autofree gchar *valid = NULL;
	gchar *clean;

	if (text == NULL || *text == '\0')
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	clean = lattice_rich_strip_controls(g_strstrip(valid), -1);
	if (g_utf8_strlen(clean, -1) > max)
	{
		gchar *cut = g_utf8_substring(clean, 0, max);

		g_free(clean);
		clean = cut;
	}
	if (*clean == '\0')
	{
		g_free(clean);
		return NULL;
	}
	return clean;
}

/* An IdP id: 1-255 printable ASCII characters (the spec's grammar is looser). */
static gboolean
valid_idp_id(
	const gchar *id
){
	gsize i;

	if (id == NULL || *id == '\0')
		return FALSE;
	for (i = 0; id[i] != '\0'; i++)
		if (i >= 255 || !g_ascii_isgraph(id[i]))
			return FALSE;
	return TRUE;
}

static const gchar *
member_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node;

	if (!json_object_has_member(object, name))
		return NULL;
	node = json_object_get_member(object, name);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/**
 * lattice_identity_providers_parse:
 * @login_flows_json: the body of GET /_matrix/client/v3/login (untrusted)
 *
 * The identity providers of the `m.login.sso` flow, validated: entries
 * without a valid id are dropped, names fall back to the id, only
 * `mxc://` icons are kept, duplicates and anything past
 * %LATTICE_HOMESERVER_MAX_IDPS are ignored.  Malformed JSON yields an
 * empty list.
 *
 * Returns: (transfer full): a #GListModel of #LatticeIdentityProvider
 */
GListModel *
lattice_identity_providers_parse(
	const gchar *login_flows_json
){
	GListStore *store;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GHashTable) seen = NULL;
	JsonNode *root;
	JsonArray *flows;
	guint i;

	store = g_list_store_new(LATTICE_TYPE_IDENTITY_PROVIDER);
	if (login_flows_json == NULL || strlen(login_flows_json) > 256 * 1024)
		return G_LIST_MODEL(store);
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, login_flows_json, -1, NULL))
		return G_LIST_MODEL(store);
	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root) ||
	    !json_object_has_member(json_node_get_object(root), "flows") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(json_node_get_object(root), "flows")))
		return G_LIST_MODEL(store);
	flows = json_object_get_array_member(json_node_get_object(root), "flows");
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; i < json_array_get_length(flows); i++)
	{
		JsonNode *flow_node = json_array_get_element(flows, i);
		JsonObject *flow;
		JsonArray *idps;
		guint j;

		if (!JSON_NODE_HOLDS_OBJECT(flow_node))
			continue;
		flow = json_node_get_object(flow_node);
		if (g_strcmp0(member_string(flow, "type"), "m.login.sso") != 0 ||
		    !json_object_has_member(flow, "identity_providers") ||
		    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(flow, "identity_providers")))
			continue;
		idps = json_object_get_array_member(flow, "identity_providers");
		for (j = 0; j < json_array_get_length(idps); j++)
		{
			JsonNode *idp_node = json_array_get_element(idps, j);
			JsonObject *idp;
			const gchar *id;
			const gchar *icon;
			LatticeIdentityProvider *provider;

			if (g_list_model_get_n_items(G_LIST_MODEL(store)) >= LATTICE_HOMESERVER_MAX_IDPS)
				break;
			if (!JSON_NODE_HOLDS_OBJECT(idp_node))
				continue;
			idp = json_node_get_object(idp_node);
			id = member_string(idp, "id");
			if (!valid_idp_id(id) || g_hash_table_contains(seen, id))
				continue;
			g_hash_table_add(seen, g_strdup(id));
			provider = g_object_new(LATTICE_TYPE_IDENTITY_PROVIDER, NULL);
			provider->id = g_strdup(id);
			provider->name = clean_text(member_string(idp, "name"), 64);
			if (provider->name == NULL)
				provider->name = g_strdup(id);
			provider->brand = clean_text(member_string(idp, "brand"), 64);
			icon = member_string(idp, "icon");
			provider->icon_mxc = (icon != NULL && g_str_has_prefix(icon, "mxc://") && strlen(icon) < 512 &&
			                      g_utf8_validate(icon, -1, NULL)) ? g_strdup(icon) : NULL;
			g_list_store_append(store, provider);
			g_object_unref(provider);
		}
	}
	return G_LIST_MODEL(store);
}

/*
 * lattice_identity_providers_from_matrix_internal:
 * @idps: a #GListModel of #MatrixIdentityProvider (matrix_login_flows_fetch_finish())
 *
 * The same rules as lattice_identity_providers_parse(), applied to what
 * matrix-glib already parsed: valid ids only, no duplicates, cleaned
 * names (falling back to the id), `mxc://` icons only, at most
 * LATTICE_HOMESERVER_MAX_IDPS.
 *
 * Returns: (transfer full): a #GListModel of #LatticeIdentityProvider
 */
GListModel *
lattice_identity_providers_from_matrix_internal(
	GListModel *idps
){
	GListStore *store;
	g_autoptr(GHashTable) seen = NULL;
	guint i;

	store = g_list_store_new(LATTICE_TYPE_IDENTITY_PROVIDER);
	seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	for (i = 0; idps != NULL && i < g_list_model_get_n_items(idps); i++)
	{
		g_autoptr(MatrixIdentityProvider) idp = g_list_model_get_item(idps, i);
		LatticeIdentityProvider *provider;
		const gchar *id;
		const gchar *icon;

		if (g_list_model_get_n_items(G_LIST_MODEL(store)) >= LATTICE_HOMESERVER_MAX_IDPS)
			break;
		id = matrix_identity_provider_get_id(idp);
		if (!valid_idp_id(id) || g_hash_table_contains(seen, id))
			continue;
		g_hash_table_add(seen, g_strdup(id));
		provider = g_object_new(LATTICE_TYPE_IDENTITY_PROVIDER, NULL);
		provider->id = g_strdup(id);
		provider->name = clean_text(matrix_identity_provider_get_name(idp), 64);
		if (provider->name == NULL)
			provider->name = g_strdup(id);
		provider->brand = clean_text(matrix_identity_provider_get_brand(idp), 64);
		icon = matrix_identity_provider_get_icon(idp);
		provider->icon_mxc = (icon != NULL && g_str_has_prefix(icon, "mxc://") && strlen(icon) < 512 &&
		                      g_utf8_validate(icon, -1, NULL)) ? g_strdup(icon) : NULL;
		g_list_store_append(store, provider);
		g_object_unref(provider);
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_identity_provider_get_id:
 * @self: a #LatticeIdentityProvider
 *
 * Returns: the id to pass to lattice_account_login_sso_async()
 */
const gchar *
lattice_identity_provider_get_id(
	LatticeIdentityProvider *self
){
	g_return_val_if_fail(LATTICE_IS_IDENTITY_PROVIDER(self), NULL);
	return self->id;
}

/**
 * lattice_identity_provider_get_name:
 * @self: a #LatticeIdentityProvider
 *
 * Returns: the name to show (plain text)
 */
const gchar *
lattice_identity_provider_get_name(
	LatticeIdentityProvider *self
){
	g_return_val_if_fail(LATTICE_IS_IDENTITY_PROVIDER(self), NULL);
	return self->name;
}

/**
 * lattice_identity_provider_get_brand:
 * @self: a #LatticeIdentityProvider
 *
 * Returns: (nullable): the brand (`github`, `gitlab`, ...), or %NULL
 */
const gchar *
lattice_identity_provider_get_brand(
	LatticeIdentityProvider *self
){
	g_return_val_if_fail(LATTICE_IS_IDENTITY_PROVIDER(self), NULL);
	return self->brand;
}

/**
 * lattice_identity_provider_get_icon_mxc:
 * @self: a #LatticeIdentityProvider
 *
 * Returns: (nullable): the icon as an `mxc://` address, or %NULL
 */
const gchar *
lattice_identity_provider_get_icon_mxc(
	LatticeIdentityProvider *self
){
	g_return_val_if_fail(LATTICE_IS_IDENTITY_PROVIDER(self), NULL);
	return self->icon_mxc;
}

/* ── LatticeHomeserver ───────────────────────────────────────────────── */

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
	gboolean  qr_login;
	gchar    *account_management_uri;
	GListModel *idps;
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
	g_clear_object(&self->idps);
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
	const gchar         *account_management_uri,
	GListModel          *idps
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
	self->idps = (idps != NULL) ? g_object_ref(idps) : G_LIST_MODEL(g_list_store_new(LATTICE_TYPE_IDENTITY_PROVIDER));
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
 * lattice_homeserver_get_identity_providers:
 * @self: a #LatticeHomeserver
 *
 * The SSO identity providers the server lists (empty when it lists none:
 * then one generic SSO button signs in through the server's own chooser).
 *
 * Returns: (transfer none): a #GListModel of #LatticeIdentityProvider
 */
GListModel *
lattice_homeserver_get_identity_providers(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), NULL);
	return self->idps;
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
 * lattice_homeserver_supports_qr_login:
 * @self: a #LatticeHomeserver
 *
 * Whether "Sign in with QR" can work here: the OAuth 2.0 server offers
 * the device authorization grant (RFC 8628), which MSC4108 needs.  The
 * rendezvous itself (MSC4388) is only known to work once a session is
 * made, so a server may still refuse it.
 *
 * Returns: %TRUE to offer sign-in with a QR code
 */
gboolean
lattice_homeserver_supports_qr_login(
	LatticeHomeserver *self
){
	g_return_val_if_fail(LATTICE_IS_HOMESERVER(self), FALSE);
	return self->qr_login;
}

/* Set by the probe when the OAuth 2.0 metadata has a device endpoint. */
void
lattice_homeserver_set_qr_login_internal(
	LatticeHomeserver *self,
	gboolean           supported
){
	self->qr_login = supported;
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
