/* lattice-backend.c - abstract frontend backend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"

/**
 * LatticeBackend:
 *
 * Abstract base of every frontend.  Built-in backends are registered by
 * the `lattice` binary; downstream tools may subclass it (from C or via GI)
 * and register their own with lattice_backend_registry_register().
 */
G_DEFINE_ABSTRACT_TYPE(LatticeBackend, lattice_backend, G_TYPE_OBJECT)

static const gchar * const no_aliases[] = { NULL };

static void
lattice_backend_class_init(
	LatticeBackendClass *klass
){
	(void)klass;
}

static void
lattice_backend_init(
	LatticeBackend *self
){
	(void)self;
}

/**
 * lattice_backend_get_name:
 * @self: a #LatticeBackend
 *
 * Returns: (transfer none): the canonical name
 */
const gchar *
lattice_backend_get_name(
	LatticeBackend *self
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), NULL);
	klass = LATTICE_BACKEND_GET_CLASS(self);
	g_return_val_if_fail(klass->get_name != NULL, NULL);
	return klass->get_name(self);
}

/**
 * lattice_backend_get_aliases:
 * @self: a #LatticeBackend
 *
 * Returns: (transfer none) (array zero-terminated=1): alternative names
 */
const gchar * const *
lattice_backend_get_aliases(
	LatticeBackend *self
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), no_aliases);
	klass = LATTICE_BACKEND_GET_CLASS(self);
	if (klass->get_aliases == NULL)
		return no_aliases;
	return klass->get_aliases(self);
}

/**
 * lattice_backend_get_description:
 * @self: a #LatticeBackend
 *
 * Returns: (transfer none): a one-line description (possibly empty)
 */
const gchar *
lattice_backend_get_description(
	LatticeBackend *self
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), "");
	klass = LATTICE_BACKEND_GET_CLASS(self);
	if (klass->get_description == NULL)
		return "";
	return klass->get_description(self);
}

/**
 * lattice_backend_get_explicit_only:
 * @self: a #LatticeBackend
 *
 * Whether @self runs only when it is named explicitly and is never
 * chosen as the fallback for an unavailable default (a frontend that
 * opens a listening port must not start because a display was missing).
 * Defaults to %FALSE when the subclass does not say.
 *
 * Returns: %TRUE if @self is never a fallback
 */
gboolean
lattice_backend_get_explicit_only(
	LatticeBackend *self
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), FALSE);
	klass = LATTICE_BACKEND_GET_CLASS(self);
	if (klass->get_explicit_only == NULL)
		return FALSE;
	return klass->get_explicit_only(self);
}

/**
 * lattice_backend_matches:
 * @self: a #LatticeBackend
 * @name: a name from `--backend`, the environment or the config
 *
 * Compares case-insensitively against the name and every alias.
 *
 * Returns: %TRUE if @name selects this backend
 */
gboolean
lattice_backend_matches(
	LatticeBackend *self,
	const gchar    *name
){
	const gchar * const *aliases;
	guint i;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), FALSE);
	if (name == NULL)
		return FALSE;
	if (g_ascii_strcasecmp(lattice_backend_get_name(self), name) == 0)
		return TRUE;
	aliases = lattice_backend_get_aliases(self);
	for (i = 0; aliases[i] != NULL; i++)
	{
		if (g_ascii_strcasecmp(aliases[i], name) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_backend_is_available:
 * @self: a #LatticeBackend
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the backend can run in this environment; otherwise
 *   %FALSE with @error explaining why
 */
gboolean
lattice_backend_is_available(
	LatticeBackend  *self,
	GError         **error
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), FALSE);
	klass = LATTICE_BACKEND_GET_CLASS(self);
	if (klass->is_available == NULL)
		return TRUE;
	return klass->is_available(self, error);
}

/**
 * lattice_backend_run:
 * @self: a #LatticeBackend
 * @app: the application core
 * @argc: remaining argument count
 * @argv: (array length=argc): remaining arguments
 *
 * Runs the frontend's main loop.
 *
 * Returns: the process exit status
 */
gint
lattice_backend_run(
	LatticeBackend *self,
	LatticeApp     *app,
	gint            argc,
	gchar         **argv
){
	LatticeBackendClass *klass;

	g_return_val_if_fail(LATTICE_IS_BACKEND(self), 1);
	g_return_val_if_fail(LATTICE_IS_APP(app), 1);
	klass = LATTICE_BACKEND_GET_CLASS(self);
	if (klass->run == NULL)
	{
		g_critical("%s does not implement run()", G_OBJECT_TYPE_NAME(self));
		return 1;
	}
	return klass->run(self, app, argc, argv);
}
