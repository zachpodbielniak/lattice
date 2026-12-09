/* lattice-error.c - the liblattice error domain
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"

G_DEFINE_QUARK(lattice-error-quark, lattice_error)

static const GEnumValue error_values[] = {
	{ LATTICE_ERROR_FAILED, "LATTICE_ERROR_FAILED", "failed" },
	{ LATTICE_ERROR_CONFIG, "LATTICE_ERROR_CONFIG", "config" },
	{ LATTICE_ERROR_IO, "LATTICE_ERROR_IO", "io" },
	{ LATTICE_ERROR_CONFLICT, "LATTICE_ERROR_CONFLICT", "conflict" },
	{ LATTICE_ERROR_BACKEND, "LATTICE_ERROR_BACKEND", "backend" },
	{ LATTICE_ERROR_THEME, "LATTICE_ERROR_THEME", "theme" },
	{ LATTICE_ERROR_PLUGIN, "LATTICE_ERROR_PLUGIN", "plugin" },
	{ LATTICE_ERROR_DENIED, "LATTICE_ERROR_DENIED", "denied" },
	{ LATTICE_ERROR_NOT_SUPPORTED, "LATTICE_ERROR_NOT_SUPPORTED", "not-supported" },
	{ LATTICE_ERROR_NOT_FOUND, "LATTICE_ERROR_NOT_FOUND", "not-found" },
	{ LATTICE_ERROR_INVALID, "LATTICE_ERROR_INVALID", "invalid" },
	{ LATTICE_ERROR_NEEDS_CONFIRMATION, "LATTICE_ERROR_NEEDS_CONFIRMATION", "needs-confirmation" },
	{ LATTICE_ERROR_TOO_LARGE, "LATTICE_ERROR_TOO_LARGE", "too-large" },
	{ LATTICE_ERROR_QUERY, "LATTICE_ERROR_QUERY", "query" },
	{ LATTICE_ERROR_NO_MEDIA, "LATTICE_ERROR_NO_MEDIA", "no-media" },
	{ 0, NULL, NULL }
};

/**
 * lattice_error_get_type:
 *
 * Returns: the #GType of #LatticeError
 */
GType
lattice_error_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeError"), error_values));
	return (GType)id;
}
