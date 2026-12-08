/* lattice-backend-registry.c - registered frontends and selection rules
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Which frontend runs is a rule, and rules live in the library: the binary
 * only collects the inputs (--backend, $LATTICE_BACKEND, ui.backend) and
 * asks lattice_backend_registry_select().
 */

#include "lattice.h"

/**
 * LatticeBackendRegistry:
 *
 * The frontends available to this process, in registration order.
 */
struct _LatticeBackendRegistry
{
	GObject    parent_instance;
	GPtrArray *backends; /* (element-type LatticeBackend) */
};

G_DEFINE_FINAL_TYPE(LatticeBackendRegistry, lattice_backend_registry, G_TYPE_OBJECT)

static void
lattice_backend_registry_finalize(
	GObject *object
){
	LatticeBackendRegistry *self;

	self = LATTICE_BACKEND_REGISTRY(object);
	g_clear_pointer(&self->backends, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_backend_registry_parent_class)->finalize(object);
}

static void
lattice_backend_registry_class_init(
	LatticeBackendRegistryClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_backend_registry_finalize;
}

static void
lattice_backend_registry_init(
	LatticeBackendRegistry *self
){
	self->backends = g_ptr_array_new_with_free_func(g_object_unref);
}

/**
 * lattice_backend_registry_new:
 *
 * Returns: (transfer full): an empty registry
 */
LatticeBackendRegistry *
lattice_backend_registry_new(void)
{
	return g_object_new(LATTICE_TYPE_BACKEND_REGISTRY, NULL);
}

/**
 * lattice_backend_registry_lookup:
 * @self: a #LatticeBackendRegistry
 * @name: a backend name or alias (case-insensitive)
 *
 * Returns: (transfer none) (nullable): the backend, or %NULL
 */
LatticeBackend *
lattice_backend_registry_lookup(
	LatticeBackendRegistry *self,
	const gchar            *name
){
	guint i;

	g_return_val_if_fail(LATTICE_IS_BACKEND_REGISTRY(self), NULL);
	if (name == NULL)
		return NULL;
	for (i = 0; i < self->backends->len; i++)
	{
		LatticeBackend *b = g_ptr_array_index(self->backends, i);

		if (lattice_backend_matches(b, name))
			return b;
	}
	return NULL;
}

/**
 * lattice_backend_registry_register:
 * @self: a #LatticeBackendRegistry
 * @backend: (transfer none): the backend to add
 * @error: return location for a #GError
 *
 * Fails if the backend's name or any alias is already taken, so a plugin
 * cannot shadow a built-in frontend.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_backend_registry_register(
	LatticeBackendRegistry  *self,
	LatticeBackend          *backend,
	GError                 **error
){
	const gchar * const *aliases;
	guint i;

	g_return_val_if_fail(LATTICE_IS_BACKEND_REGISTRY(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_BACKEND(backend), FALSE);

	if (lattice_backend_registry_lookup(self, lattice_backend_get_name(backend)) != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND,
		            "a backend named \"%s\" is already registered", lattice_backend_get_name(backend));
		return FALSE;
	}
	aliases = lattice_backend_get_aliases(backend);
	for (i = 0; aliases[i] != NULL; i++)
	{
		if (lattice_backend_registry_lookup(self, aliases[i]) != NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND,
			            "backend alias \"%s\" is already taken", aliases[i]);
			return FALSE;
		}
	}
	g_ptr_array_add(self->backends, g_object_ref(backend));
	return TRUE;
}

/**
 * lattice_backend_registry_list:
 * @self: a #LatticeBackendRegistry
 *
 * Returns: (transfer container) (element-type LatticeBackend): the backends
 */
GPtrArray *
lattice_backend_registry_list(
	LatticeBackendRegistry *self
){
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_BACKEND_REGISTRY(self), NULL);
	out = g_ptr_array_new();
	for (i = 0; i < self->backends->len; i++)
		g_ptr_array_add(out, g_ptr_array_index(self->backends, i));
	return out;
}

/*
 * require_explicit:
 *
 * An explicitly requested backend must exist and be usable: silently
 * running a different frontend than the one asked for is never right.
 */
static LatticeBackend *
require_explicit(
	LatticeBackendRegistry  *self,
	const gchar             *name,
	const gchar             *source,
	GError                 **error
){
	LatticeBackend *b;
	g_autoptr(GError) why = NULL;

	b = lattice_backend_registry_lookup(self, name);
	if (b == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND,
		            "unknown backend \"%s\" (from %s); this build has: %s", name, source,
		            self->backends->len > 0 ? "see --list-backends" : "none");
		return NULL;
	}
	if (!lattice_backend_is_available(b, &why))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND,
		            "backend \"%s\" (from %s) cannot run here: %s", lattice_backend_get_name(b),
		            source, why != NULL ? why->message : "unavailable");
		return NULL;
	}
	return b;
}

/**
 * lattice_backend_registry_select:
 * @self: a #LatticeBackendRegistry
 * @cli_choice: (nullable): the `--backend` value
 * @env_choice: (nullable): `$LATTICE_BACKEND` (empty counts as unset)
 * @config_choice: (nullable): the `ui.backend` value
 * @config_is_explicit: whether the config file set `ui.backend` itself
 *   rather than it coming from the default
 * @notice: (out) (optional) (nullable) (transfer full): set to a message
 *   when a fallback happened
 * @error: return location for a #GError
 *
 * Chooses the frontend.  The first of @cli_choice, @env_choice and an
 * explicit @config_choice decides, and must be available.  With none of
 * them, the default (@config_choice or %LATTICE_DEFAULT_BACKEND) is tried
 * and, if it cannot run (no display), the first available backend is used
 * instead with a @notice explaining the fallback.  A backend that is
 * explicit-only (lattice_backend_get_explicit_only(): the web frontend)
 * is never that fallback.
 *
 * Returns: (transfer none) (nullable): the backend, or %NULL on error
 */
LatticeBackend *
lattice_backend_registry_select(
	LatticeBackendRegistry  *self,
	const gchar             *cli_choice,
	const gchar             *env_choice,
	const gchar             *config_choice,
	gboolean                 config_is_explicit,
	gchar                  **notice,
	GError                 **error
){
	const gchar *wanted;
	LatticeBackend *b;
	g_autoptr(GError) why = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_BACKEND_REGISTRY(self), NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);
	if (notice != NULL)
		*notice = NULL;

	if (cli_choice != NULL && *cli_choice != '\0')
		return require_explicit(self, cli_choice, "--backend", error);
	if (env_choice != NULL && *env_choice != '\0')
		return require_explicit(self, env_choice, "$LATTICE_BACKEND", error);
	if (config_is_explicit && config_choice != NULL && *config_choice != '\0')
		return require_explicit(self, config_choice, "ui.backend in the config", error);

	wanted = (config_choice != NULL && *config_choice != '\0') ? config_choice : LATTICE_DEFAULT_BACKEND;
	b = lattice_backend_registry_lookup(self, wanted);
	if (b != NULL && lattice_backend_is_available(b, &why))
		return b;

	for (i = 0; i < self->backends->len; i++)
	{
		LatticeBackend *alt = g_ptr_array_index(self->backends, i);

		/* an explicit-only backend (the web server) is never a fallback */
		if (alt != b && !lattice_backend_get_explicit_only(alt) && lattice_backend_is_available(alt, NULL))
		{
			if (notice != NULL)
				*notice = g_strdup_printf("default backend \"%s\" is unavailable (%s); using \"%s\"",
				                          wanted, why != NULL ? why->message : "not built",
				                          lattice_backend_get_name(alt));
			return alt;
		}
	}
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_BACKEND,
	            "no usable backend: \"%s\" %s and no other backend can run here", wanted,
	            b == NULL ? "is not built" : "is unavailable");
	return NULL;
}
