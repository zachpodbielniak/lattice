/* lattice-suet-runtime.h - sandboxed Tallow plugins on the suet VM
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SUET_RUNTIME_H
#define LATTICE_SUET_RUNTIME_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"
#include "plugin/lattice-plugin-runtime.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_SUET_RUNTIME (lattice_suet_runtime_get_type ())

G_DECLARE_FINAL_TYPE(LatticeSuetRuntime, lattice_suet_runtime, LATTICE, SUET_RUNTIME, GObject)

LatticeSuetRuntime *
lattice_suet_runtime_new(
	gint64 max_steps,
	gint64 max_memory_bytes
);

const gchar *
lattice_suet_runtime_get_host_module_source(void);

G_END_DECLS

#endif /* LATTICE_SUET_RUNTIME_H */
