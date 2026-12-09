/* lattice-plugin-runtime.c - the interface every plugin language implements
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A runtime instance runs exactly one plugin in its own sandbox: one
 * lua_State per Lua plugin, one TallowSuet per Tallow plugin.  The
 * wrappers here never report success for a missing vfunc: a missing
 * load or call_hook is %LATTICE_ERROR_NOT_SUPPORTED.
 */

#include "lattice.h"

#include <string.h>

/**
 * LatticePluginRuntime:
 *
 * A sandboxed language runtime for one plugin.
 */
G_DEFINE_INTERFACE(LatticePluginRuntime, lattice_plugin_runtime, G_TYPE_OBJECT)

static void
lattice_plugin_runtime_default_init(
	LatticePluginRuntimeInterface *iface
){
	(void)iface;
}

/**
 * lattice_plugin_runtime_load:
 * @self: a #LatticePluginRuntime
 * @plugin: the plugin to run (its manifest already validated)
 * @error: return location for a #GError
 *
 * Loads @plugin's entry script into a fresh sandbox and runs its
 * registration.
 *
 * Returns: %TRUE when the plugin loaded
 */
gboolean
lattice_plugin_runtime_load(
	LatticePluginRuntime  *self,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticePluginRuntimeInterface *iface;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_RUNTIME(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_PLUGIN(plugin), FALSE);

	iface = LATTICE_PLUGIN_RUNTIME_GET_IFACE(self);
	if (iface->load == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "%s cannot load plugins", G_OBJECT_TYPE_NAME(self));
		return FALSE;
	}
	return iface->load(self, plugin, error);
}

/**
 * lattice_plugin_runtime_prepare:
 * @self: a #LatticePluginRuntime
 * @plugin: the plugin to run (its manifest already validated)
 * @error: return location for a #GError
 *
 * Reads @plugin's entry script and compiles it into a fresh sandbox
 * without running any of it.  This reads the disk and may take a while:
 * call it on a worker thread, then lattice_plugin_runtime_load() on the
 * main loop, which only runs the registration.  Optional: load prepares
 * by itself when this was not called (blocking).  A runtime without this
 * step does everything in load.
 *
 * Returns: %TRUE when the plugin is ready to load
 */
gboolean
lattice_plugin_runtime_prepare(
	LatticePluginRuntime  *self,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticePluginRuntimeInterface *iface;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_RUNTIME(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_PLUGIN(plugin), FALSE);

	iface = LATTICE_PLUGIN_RUNTIME_GET_IFACE(self);
	if (iface->prepare == NULL)
		return TRUE;
	return iface->prepare(self, plugin, error);
}

/**
 * lattice_plugin_runtime_call_hook:
 * @self: a #LatticePluginRuntime
 * @hook: the hook to call
 * @payload: the event, an `a{sv}` dictionary
 * @result: (out) (optional) (nullable) (transfer full): what the hook
 *   returned, an `a{sv}` with `text` and/or `veto`/`reason`
 * @error: return location for a #GError
 *
 * Calls the plugin's `on_<hook>` function under the runtime's budget.
 *
 * Returns: %TRUE when the call returned
 */
gboolean
lattice_plugin_runtime_call_hook(
	LatticePluginRuntime  *self,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	GError               **error
){
	LatticePluginRuntimeInterface *iface;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_RUNTIME(self), FALSE);
	g_return_val_if_fail(payload != NULL, FALSE);
	g_return_val_if_fail(g_variant_is_of_type(payload, G_VARIANT_TYPE_VARDICT), FALSE);

	if (result != NULL)
		*result = NULL;
	iface = LATTICE_PLUGIN_RUNTIME_GET_IFACE(self);
	if (iface->call_hook == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "%s cannot call hooks", G_OBJECT_TYPE_NAME(self));
		return FALSE;
	}
	return iface->call_hook(self, hook, payload, result, error);
}

/**
 * lattice_plugin_runtime_unload:
 * @self: a #LatticePluginRuntime
 *
 * Drops the plugin's sandbox (a no-op when nothing is loaded or the
 * runtime has no unload).
 */
void
lattice_plugin_runtime_unload(
	LatticePluginRuntime *self
){
	LatticePluginRuntimeInterface *iface;

	g_return_if_fail(LATTICE_IS_PLUGIN_RUNTIME(self));
	iface = LATTICE_PLUGIN_RUNTIME_GET_IFACE(self);
	if (iface->unload != NULL)
		iface->unload(self);
}

/**
 * lattice_plugin_runtime_is_supported:
 * @runtime: a runtime name, `lua` or `tallow`
 *
 * Whether this build of liblattice can run plugins written for @runtime
 * (`LUA=1` and `SUET=1` at build time).
 *
 * Returns: %TRUE if @runtime is available
 */
gboolean
lattice_plugin_runtime_is_supported(
	const gchar *runtime
){
	if (g_strcmp0(runtime, "lua") == 0)
	{
#ifdef LATTICE_HAVE_LUA
		return TRUE;
#else
		return FALSE;
#endif
	}
	if (g_strcmp0(runtime, "tallow") == 0)
	{
#ifdef LATTICE_HAVE_SUET
		return TRUE;
#else
		return FALSE;
#endif
	}
	return FALSE;
}

/**
 * lattice_plugin_runtime_new_for_name:
 * @runtime: `lua` or `tallow`
 * @config: (nullable): the configuration supplying the limits
 *   (`plugins.lua_max_*`, `plugins.tallow_max_*`); %NULL for defaults
 * @error: return location for a #GError
 *
 * Makes a runtime for one plugin, with this configuration's budgets.
 * Fails with %LATTICE_ERROR_NOT_SUPPORTED for a runtime this build lacks
 * and %LATTICE_ERROR_PLUGIN for an unknown name.
 *
 * Returns: (transfer full) (nullable): a new runtime
 */
LatticePluginRuntime *
lattice_plugin_runtime_new_for_name(
	const gchar    *runtime,
	LatticeConfig  *config,
	GError        **error
){
	g_autoptr(LatticeConfig) defaults = NULL;

	g_return_val_if_fail(runtime != NULL, NULL);

	if (strcmp(runtime, "lua") != 0 && strcmp(runtime, "tallow") != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "unknown plugin runtime \"%s\"", runtime);
		return NULL;
	}
	if (!lattice_plugin_runtime_is_supported(runtime))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "this build of lattice has no %s plugin runtime", runtime);
		return NULL;
	}
	if (config == NULL)
	{
		defaults = lattice_config_new();
		config = defaults;
	}

	/* the budgets come from the schema-validated config: always in range */
	if (strcmp(runtime, "lua") == 0)
		return LATTICE_PLUGIN_RUNTIME(lattice_lua_runtime_new(
			lattice_config_get_int(config, "plugins.lua_max_instructions"),
			lattice_config_get_int(config, "plugins.lua_max_memory_mb") * 1024 * 1024));
	return LATTICE_PLUGIN_RUNTIME(lattice_suet_runtime_new(
		lattice_config_get_int(config, "plugins.tallow_max_steps"),
		lattice_config_get_int(config, "plugins.tallow_max_memory_mb") * 1024 * 1024));
}
