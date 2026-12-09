/* plugin-test-util.h - helpers shared by the plugin test suites
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every test runs in the private HOME/XDG/TMPDIR `make tests` sets up, so
 * plugin directories are made under g_get_tmp_dir() and plugin storage
 * lands in the private $XDG_DATA_HOME.
 */

#ifndef PLUGIN_TEST_UTIL_H
#define PLUGIN_TEST_UTIL_H

#include <lattice.h>
#include <glib/gstdio.h>
#include <string.h>

/*
 * test_plugin_root:
 *
 * A fresh, empty directory for one test's plugins.
 */
G_GNUC_UNUSED static gchar *
test_plugin_root(
	const gchar *name
){
	gchar *root;
	gchar *cmd;

	root = g_build_filename(g_get_tmp_dir(), "plugins", name, NULL);
	cmd = g_strdup_printf("rm -rf '%s'", root);
	g_assert_true(g_spawn_command_line_sync(cmd, NULL, NULL, NULL, NULL));
	g_free(cmd);
	g_assert_cmpint(g_mkdir_with_parents(root, 0700), ==, 0);
	return root;
}

/*
 * write_file:
 *
 * Writes @text to @dir/@name, creating @dir.
 */
G_GNUC_UNUSED static void
write_file(
	const gchar *dir,
	const gchar *name,
	const gchar *text
){
	gchar *path;

	g_assert_cmpint(g_mkdir_with_parents(dir, 0700), ==, 0);
	path = g_build_filename(dir, name, NULL);
	g_assert_true(g_file_set_contents(path, text, -1, NULL));
	g_free(path);
}

/*
 * write_plugin:
 *
 * A plugin directory @root/@id with a manifest and an entry script.
 * @capabilities and @hooks are YAML flow lists ("[\"commands\"]").
 * Returns the directory (free it).
 */
G_GNUC_UNUSED static gchar *
write_plugin_extra(
	const gchar *root,
	const gchar *id,
	const gchar *runtime,
	const gchar *capabilities,
	const gchar *hooks,
	const gchar *extra,
	const gchar *source
){
	gchar *dir;
	gchar *manifest;
	const gchar *entry;

	entry = g_strcmp0(runtime, "tallow") == 0 ? "main.tlw" : "main.lua";
	dir = g_build_filename(root, id, NULL);
	manifest = g_strdup_printf("id: \"%s\"\nversion: \"1.0.0\"\nruntime: \"%s\"\nentry: \"%s\"\n"
	                           "capabilities: %s\nhooks: %s\n%s", id, runtime, entry, capabilities, hooks,
	                           extra != NULL ? extra : "");
	write_file(dir, "plugin.yaml", manifest);
	write_file(dir, entry, source);
	g_free(manifest);
	return dir;
}

/* A plugin whose manifest declares nothing beyond capabilities and hooks. */
G_GNUC_UNUSED static gchar *
write_plugin(
	const gchar *root,
	const gchar *id,
	const gchar *runtime,
	const gchar *capabilities,
	const gchar *hooks,
	const gchar *source
){
	return write_plugin_extra(root, id, runtime, capabilities, hooks, NULL, source);
}

/*
 * test_turn_on_all:
 *
 * Plugins are opt-in: turns on every plugin @manager discovered
 * (plugins.enable), then loads them again.  The tests that are about
 * something else use it; the opt-in itself has tests of its own.
 */
G_GNUC_UNUSED static void
test_turn_on_all(
	LatticePluginManager *manager
){
	GListModel *list = lattice_plugin_manager_get_plugins(manager);
	g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
	GError *error = NULL;
	guint i;

	if (list == NULL || g_list_model_get_n_items(list) == 0)
		lattice_plugin_manager_load_all(manager);
	list = lattice_plugin_manager_get_plugins(manager);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(list, i);

		g_ptr_array_add(ids, g_strdup(lattice_plugin_get_id(plugin)));
	}
	g_ptr_array_add(ids, NULL);
	g_assert_true(lattice_config_set_string_list(lattice_plugin_manager_get_config(manager), "plugins.enable",
	                                             (const gchar * const *)ids->pdata, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(manager);
}

/*
 * test_manager:
 *
 * A manager over @root only, with @grants (NULL-terminated) and optional
 * Lua limits (0 keeps the default), already loaded.
 */
G_GNUC_UNUSED static LatticePluginManager *
test_manager(
	const gchar         *root,
	const gchar * const *grants,
	gint64               lua_instructions,
	gint64               lua_memory_mb
){
	LatticeConfig *config;
	LatticePluginManager *manager;
	const gchar *path[2];
	GError *error = NULL;

	config = lattice_config_new();
	if (grants != NULL)
		g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, &error));
	if (lua_instructions > 0)
		g_assert_true(lattice_config_set_int(config, "plugins.lua_max_instructions", lua_instructions, &error));
	if (lua_memory_mb > 0)
		g_assert_true(lattice_config_set_int(config, "plugins.lua_max_memory_mb", lua_memory_mb, &error));
	g_assert_no_error(error);
	manager = lattice_plugin_manager_new(config);
	g_object_unref(config);
	path[0] = root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	test_turn_on_all(manager);
	return manager;
}

/*
 * expect_state:
 *
 * Asserts plugin @id is in @state, printing its reason when it is not.
 */
G_GNUC_UNUSED static LatticePlugin *
expect_state(
	LatticePluginManager *manager,
	const gchar          *id,
	LatticePluginState    state
){
	LatticePlugin *plugin;

	plugin = lattice_plugin_manager_lookup(manager, id);
	g_assert_nonnull(plugin);
	if (lattice_plugin_get_state(plugin) != state)
		g_error("plugin %s: state %d, expected %d (%s)", id, lattice_plugin_get_state(plugin), state,
		        lattice_plugin_get_state_reason(plugin) != NULL ? lattice_plugin_get_state_reason(plugin) : "");
	return plugin;
}

/*
 * run_command:
 *
 * Runs /@line; returns the output (free it) or NULL with @error set.
 */
G_GNUC_UNUSED static gchar *
run_command(
	LatticePluginManager  *manager,
	const gchar           *line,
	GError               **error
){
	gchar *output = NULL;

	if (!lattice_plugin_manager_run_command(manager, "!room:example.org", line, &output, error))
		return NULL;
	return output != NULL ? output : g_strdup("");
}

#endif /* PLUGIN_TEST_UTIL_H */
