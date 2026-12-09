/* lattice-plugin-runtime.h - the interface every plugin language implements
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PLUGIN_RUNTIME_H
#define LATTICE_PLUGIN_RUNTIME_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include "core/lattice-types.h"
#include "plugin/lattice-plugin.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_PLUGIN_RUNTIME (lattice_plugin_runtime_get_type ())

G_DECLARE_INTERFACE(LatticePluginRuntime, lattice_plugin_runtime, LATTICE, PLUGIN_RUNTIME, GObject)

/**
 * LatticePluginRuntimeInterface:
 * @parent_iface: the parent interface
 * @load: loads @plugin's entry script into a fresh sandbox and runs its
 *   registration (Lua: the chunk, then `plugin_register()` if defined;
 *   Tallow: `plugin_register()`, which must exist)
 * @call_hook: calls the plugin's `on_<hook>` function with @payload (an
 *   `a{sv}` dictionary) under the runtime's budget; @result receives an
 *   `a{sv}` with `text` (s) and/or `veto` (b) and `reason` (s), or %NULL
 * @unload: drops the sandbox; the runtime can be loaded again
 *
 * One instance runs one plugin.  Errors are %LATTICE_ERROR_PLUGIN for a
 * failed load or call (runtime error, budget, memory) and
 * %LATTICE_ERROR_DENIED when a host call was refused for want of a
 * capability; nothing a plugin does aborts the process.
 */
struct _LatticePluginRuntimeInterface
{
	GTypeInterface parent_iface;

	gboolean (*load)      (LatticePluginRuntime  *self,
	                       LatticePlugin         *plugin,
	                       GError               **error);
	gboolean (*call_hook) (LatticePluginRuntime  *self,
	                       LatticePluginHook      hook,
	                       GVariant              *payload,
	                       GVariant             **result,
	                       GError               **error);
	void     (*unload)    (LatticePluginRuntime  *self);
	gboolean (*prepare)   (LatticePluginRuntime  *self,
	                       LatticePlugin         *plugin,
	                       GError               **error);

	/*< private >*/
	gpointer padding[7];
};

gboolean
lattice_plugin_runtime_load(
	LatticePluginRuntime  *self,
	LatticePlugin         *plugin,
	GError               **error
);

gboolean
lattice_plugin_runtime_prepare(
	LatticePluginRuntime  *self,
	LatticePlugin         *plugin,
	GError               **error
);

gboolean
lattice_plugin_runtime_call_hook(
	LatticePluginRuntime  *self,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	GError               **error
);

void
lattice_plugin_runtime_unload(
	LatticePluginRuntime *self
);

gboolean
lattice_plugin_runtime_is_supported(
	const gchar *runtime
);

LatticePluginRuntime *
lattice_plugin_runtime_new_for_name(
	const gchar    *runtime,
	LatticeConfig  *config,
	GError        **error
);

G_END_DECLS

#endif /* LATTICE_PLUGIN_RUNTIME_H */
