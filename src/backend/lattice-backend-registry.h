/* lattice-backend-registry.h - registered frontends and selection rules
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_BACKEND_REGISTRY_H
#define LATTICE_BACKEND_REGISTRY_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_BACKEND_REGISTRY (lattice_backend_registry_get_type ())

G_DECLARE_FINAL_TYPE(LatticeBackendRegistry, lattice_backend_registry, LATTICE, BACKEND_REGISTRY, GObject)

/**
 * LATTICE_DEFAULT_BACKEND:
 *
 * The backend used when nothing selects one.
 */
#define LATTICE_DEFAULT_BACKEND "gtk4"

LatticeBackendRegistry *
lattice_backend_registry_new(void);

gboolean
lattice_backend_registry_register(
	LatticeBackendRegistry  *self,
	LatticeBackend          *backend,
	GError                 **error
);

LatticeBackend *
lattice_backend_registry_lookup(
	LatticeBackendRegistry *self,
	const gchar            *name
);

GPtrArray *
lattice_backend_registry_list(
	LatticeBackendRegistry *self
);

LatticeBackend *
lattice_backend_registry_select(
	LatticeBackendRegistry  *self,
	const gchar             *cli_choice,
	const gchar             *env_choice,
	const gchar             *config_choice,
	gboolean                 config_is_explicit,
	gchar                  **notice,
	GError                 **error
);

G_END_DECLS

#endif /* LATTICE_BACKEND_REGISTRY_H */
