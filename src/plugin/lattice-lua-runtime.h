/* lattice-lua-runtime.h - sandboxed LuaJIT plugins
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_LUA_RUNTIME_H
#define LATTICE_LUA_RUNTIME_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"
#include "plugin/lattice-plugin-runtime.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_LUA_RUNTIME (lattice_lua_runtime_get_type ())

G_DECLARE_FINAL_TYPE(LatticeLuaRuntime, lattice_lua_runtime, LATTICE, LUA_RUNTIME, GObject)

LatticeLuaRuntime *
lattice_lua_runtime_new(
	gint64 max_instructions,
	gint64 max_memory_bytes
);

G_END_DECLS

#endif /* LATTICE_LUA_RUNTIME_H */
