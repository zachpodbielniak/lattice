/* test-plugin-manifest.c - plugin.yaml validation, discovery and grants
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Manifests are untrusted input: every malformed shape must be refused
 * with LATTICE_ERROR_PLUGIN, never crash, never load.
 */

#include "plugin-test-util.h"

#include <unistd.h>

/* LOADED where this build runs Lua, FAILED (NOT_SUPPORTED) where it does not */
static LatticePluginState
lua_loaded_state(void)
{
	return lattice_plugin_runtime_is_supported("lua") ? LATTICE_PLUGIN_STATE_LOADED : LATTICE_PLUGIN_STATE_FAILED;
}

/* writes a manifest (and a main.lua) into a fresh dir; returns the dir */
static gchar *
manifest_dir(
	const gchar *name,
	const gchar *manifest
){
	gchar *root;
	gchar *dir;

	root = test_plugin_root(name);
	dir = g_build_filename(root, "p", NULL);
	write_file(dir, "plugin.yaml", manifest);
	write_file(dir, "main.lua", "-- nothing\n");
	g_free(root);
	return dir;
}

static void
expect_refused(
	const gchar *name,
	const gchar *manifest,
	const gchar *needle
){
	g_autofree gchar *dir = manifest_dir(name, manifest);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePlugin) plugin = NULL;

	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_null(plugin);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	if (needle != NULL && strstr(error->message, needle) == NULL)
		g_error("%s: \"%s\" lacks \"%s\"", name, error->message, needle);
}

/* a good manifest: every field read, defaults filled */
static void
test_valid(void)
{
	g_autofree gchar *dir = manifest_dir("valid",
		"id: \"good-1\"\nname: \"Good\"\nversion: \"2.0\"\ndescription: \"d\"\nruntime: \"lua\"\n"
		"entry: \"main.lua\"\ncapabilities: [\"commands\", \"storage\"]\nhooks: [\"command\", \"before-send\"]\n");
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);
	g_auto(GStrv) requested = NULL;
	g_auto(GStrv) granted = NULL;

	g_assert_no_error(error);
	g_assert_cmpstr(lattice_plugin_get_id(plugin), ==, "good-1");
	g_assert_cmpstr(lattice_plugin_get_name(plugin), ==, "Good");
	g_assert_cmpstr(lattice_plugin_get_version(plugin), ==, "2.0");
	g_assert_cmpstr(lattice_plugin_get_runtime(plugin), ==, "lua");
	g_assert_true(g_str_has_suffix(lattice_plugin_get_entry_path(plugin), "/p/main.lua"));
	g_assert_cmpint(lattice_plugin_get_state(plugin), ==, LATTICE_PLUGIN_STATE_UNLOADED);
	requested = lattice_plugin_get_requested_capabilities(plugin);
	g_assert_cmpuint(g_strv_length(requested), ==, 2);
	{
		/* the question before it is turned on: all of it, or the one thing asked about */
		const gchar *one[] = { "storage", NULL };
		const gchar *none[] = { NULL };
		g_autofree gchar *all = lattice_plugin_describe_consent(plugin, NULL);
		g_autofree gchar *some = lattice_plugin_describe_consent(plugin, one);
		g_autofree gchar *nothing = lattice_plugin_describe_consent(plugin, none);

		g_assert_nonnull(strstr(all, lattice_plugin_capability_describe("commands")));
		g_assert_nonnull(strstr(all, lattice_plugin_capability_describe("storage")));
		g_assert_null(strstr(some, lattice_plugin_capability_describe("commands")));
		g_assert_nonnull(strstr(some, lattice_plugin_capability_describe("storage")));
		g_assert_nonnull(strstr(nothing, "asks for nothing"));
	}
	granted = lattice_plugin_get_granted_capabilities(plugin);
	g_assert_cmpuint(g_strv_length(granted), ==, 0);   /* asking grants nothing */
	g_assert_false(lattice_plugin_has_capability(plugin, "commands"));
	g_assert_true(lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_COMMAND));
	g_assert_true(lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_BEFORE_SEND));
	g_assert_false(lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_TIMER));
}

/* ids: [a-z0-9-]{1,64} */
static void
test_bad_ids(void)
{
	const gchar *bad[] = { "\"\"", "\"Upper\"", "\"has space\"", "\"dot.dot\"", "\"../x\"", "\"a/b\"",
	                       "\"under_score\"", "\"ünï\"",
	                       "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"", NULL };
	guint i;

	for (i = 0; bad[i] != NULL; i++)
	{
		g_autofree gchar *m = g_strdup_printf("id: %s\nruntime: \"lua\"\nentry: \"main.lua\"\n", bad[i]);

		expect_refused("bad-id", m, "id");
	}
	g_assert_true(lattice_plugin_validate_id("ok-123", NULL));
	expect_refused("no-id", "runtime: \"lua\"\nentry: \"main.lua\"\n", "\"id\" is required");
	expect_refused("list-id", "id: [\"a\"]\nruntime: \"lua\"\nentry: \"main.lua\"\n", "must be a string");
}

/* runtime: lua | tallow only */
static void
test_unknown_runtime(void)
{
	expect_refused("rt-python", "id: \"x\"\nruntime: \"python\"\nentry: \"main.lua\"\n", "unknown runtime");
	expect_refused("rt-missing", "id: \"x\"\nentry: \"main.lua\"\n", "\"runtime\" is required");
	expect_refused("rt-native", "id: \"x\"\nruntime: \"native\"\nentry: \"main.lua\"\n", "unknown runtime");
}

/* entries must stay inside the plugin directory */
static void
test_path_traversal(void)
{
	expect_refused("trav-dotdot", "id: \"x\"\nruntime: \"lua\"\nentry: \"../main.lua\"\n", "..");
	expect_refused("trav-mid", "id: \"x\"\nruntime: \"lua\"\nentry: \"sub/../../etc/passwd\"\n", "..");
	expect_refused("trav-abs", "id: \"x\"\nruntime: \"lua\"\nentry: \"/etc/passwd\"\n", "relative");
	expect_refused("trav-home", "id: \"x\"\nruntime: \"lua\"\nentry: \"~/main.lua\"\n", "relative");
	expect_refused("trav-dot", "id: \"x\"\nruntime: \"lua\"\nentry: \"./main.lua\"\n", NULL);
	expect_refused("trav-missing", "id: \"x\"\nruntime: \"lua\"\nentry: \"nope.lua\"\n", "entry");
	expect_refused("trav-dir", "id: \"x\"\nruntime: \"lua\"\nentry: \"sub\"\n", NULL);
}

/* a symlink pointing out of the plugin directory is refused */
static void
test_symlink_escape(void)
{
	g_autofree gchar *dir = manifest_dir("symlink",
		"id: \"x\"\nruntime: \"lua\"\nentry: \"evil.lua\"\n");
	g_autofree gchar *outside = g_build_filename(g_get_tmp_dir(), "outside.lua", NULL);
	g_autofree gchar *link = g_build_filename(dir, "evil.lua", NULL);
	g_autofree gchar *inner = g_build_filename(dir, "inner.lua", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePlugin) plugin = NULL;

	g_assert_true(g_file_set_contents(outside, "-- outside\n", -1, NULL));
	g_assert_cmpint(symlink(outside, link), ==, 0);
	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_null(plugin);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_assert_nonnull(strstr(error->message, "outside"));
	g_clear_error(&error);

	/* a symlink that stays inside is fine */
	g_assert_cmpint(g_unlink(link), ==, 0);
	g_assert_cmpint(symlink("main.lua", link), ==, 0);
	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_no_error(error);
	g_assert_nonnull(plugin);
	(void)inner;
}

/* the manifest itself, as a symlink out of the directory, is refused */
static void
test_manifest_symlink(void)
{
	g_autofree gchar *root = test_plugin_root("manifest-link");
	g_autofree gchar *dir = g_build_filename(root, "p", NULL);
	g_autofree gchar *outside = g_build_filename(root, "real.yaml", NULL);
	g_autofree gchar *link = g_build_filename(dir, "plugin.yaml", NULL);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePlugin) plugin = NULL;

	write_file(dir, "main.lua", "--\n");
	g_assert_true(g_file_set_contents(outside, "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\n", -1, NULL));
	g_assert_cmpint(symlink(outside, link), ==, 0);
	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_null(plugin);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
}

/* malformed shapes: unknown keys, capabilities, hooks; binary and oversize */
static void
test_malformed(void)
{
	g_autofree gchar *huge = NULL;
	GString *big;

	expect_refused("unknown-key", "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\nsudo: true\n", "unknown key");
	expect_refused("unknown-cap", "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\ncapabilities: [\"root\"]\n",
	               "unknown capability");
	expect_refused("dup-cap", "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\n"
	               "capabilities: [\"storage\", \"storage\"]\n", "twice");
	expect_refused("cap-map", "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\ncapabilities: {a: b}\n", "list");
	expect_refused("unknown-hook", "id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\nhooks: [\"on_boot\"]\n",
	               "unknown hook");
	expect_refused("not-map", "- a\n- b\n", "mapping");
	expect_refused("bad-yaml", "id: [unclosed\n", NULL);
	expect_refused("binary", "id: \"x\"\n\x01\xff\xfe\n", NULL);
	expect_refused("ctrl", "id: \"x\"\nname: \"a\\x07b\"\nruntime: \"lua\"\nentry: \"main.lua\"\n", "control");

	big = g_string_new("id: \"x\"\nruntime: \"lua\"\nentry: \"main.lua\"\ndescription: \"");
	while (big->len < LATTICE_PLUGIN_MANIFEST_MAX_BYTES + 10)
		g_string_append(big, "aaaaaaaaaaaaaaaa");
	g_string_append(big, "\"\n");
	huge = g_string_free(big, FALSE);
	expect_refused("oversize", huge, "too large");
}

/* discovery: first id wins, disabled is honoured, broken ones warned */
static void
test_discovery(void)
{
	g_autofree gchar *root1 = test_plugin_root("disc1");
	g_autofree gchar *root2 = test_plugin_root("disc2");
	g_autofree gchar *a = write_plugin(root1, "dup", "lua", "[]", "[]", "x = 1\n");
	g_autofree gchar *b = write_plugin(root2, "dup", "lua", "[]", "[]", "x = 2\n");
	g_autofree gchar *c = write_plugin(root2, "off", "lua", "[]", "[]", "x = 3\n");
	g_autofree gchar *broken = g_build_filename(root2, "broken", NULL);
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	g_auto(GStrv) warnings = NULL;
	const gchar *disabled[] = { "off", NULL };
	const gchar *path[] = { root1, root2, NULL };
	LatticePlugin *dup;
	guint i;
	gboolean saw_shadow;
	gboolean saw_broken;

	write_file(broken, "plugin.yaml", "id: \"broken\"\nruntime: \"cobol\"\nentry: \"main.lua\"\n");
	g_assert_true(lattice_config_set_string_list(config, "plugins.disabled", disabled, NULL));
	manager = lattice_plugin_manager_new(config);
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);

	g_assert_cmpuint(g_list_model_get_n_items(lattice_plugin_manager_get_plugins(manager)), ==, 2);
	dup = expect_state(manager, "dup", lua_loaded_state());
	g_assert_true(g_str_has_prefix(lattice_plugin_get_dir(dup), root1) ||
	              strstr(lattice_plugin_get_dir(dup), "disc1") != NULL);
	expect_state(manager, "off", LATTICE_PLUGIN_STATE_DISABLED);
	g_assert_null(lattice_plugin_manager_lookup(manager, "broken"));

	warnings = lattice_plugin_manager_get_warnings(manager);
	saw_shadow = FALSE;
	saw_broken = FALSE;
	for (i = 0; warnings[i] != NULL; i++)
	{
		saw_shadow |= strstr(warnings[i], "already provided") != NULL;
		saw_broken |= strstr(warnings[i], "unknown runtime") != NULL;
	}
	g_assert_true(saw_shadow);
	g_assert_true(saw_broken);
}

/* plugins.enabled: false loads nothing */
static void
test_disabled_globally(void)
{
	g_autofree gchar *root = test_plugin_root("off-all");
	g_autofree gchar *a = write_plugin(root, "a", "lua", "[]", "[]", "x = 1\n");
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	const gchar *path[] = { root, NULL };

	g_assert_true(lattice_config_set_boolean(config, "plugins.enabled", FALSE, NULL));
	manager = lattice_plugin_manager_new(config);
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	g_assert_true(lattice_plugin_manager_is_loaded(manager));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_plugin_manager_get_plugins(manager)), ==, 0);
}

/* grants: only requested capabilities, malformed entries warned */
static void
test_grants(void)
{
	g_autofree gchar *root = test_plugin_root("grants");
	g_autofree gchar *a = write_plugin(root, "g", "lua", "[\"storage\", \"notify\"]", "[]", "x = 1\n");
	const gchar *grants[] = { "g:storage", "g:send_messages", "g", "g:root", "other:storage", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_auto(GStrv) warnings = lattice_plugin_manager_get_warnings(manager);
	LatticePlugin *plugin;

	plugin = expect_state(manager, "g", lua_loaded_state());
	g_assert_true(lattice_plugin_has_capability(plugin, "storage"));
	g_assert_false(lattice_plugin_has_capability(plugin, "notify"));        /* requested, not granted */
	g_assert_false(lattice_plugin_has_capability(plugin, "send_messages")); /* granted, not requested */
	{
		guint grant_warnings = 0;
		guint i;

		for (i = 0; warnings[i] != NULL; i++)
			grant_warnings += g_str_has_prefix(warnings[i], "plugins.grants") ? 1 : 0;
		g_assert_cmpuint(grant_warnings, ==, 3);
	}
}

/* the default search path: plugins.dirs, then the user dir, then the system dir */
static void
test_search_path(void)
{
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	g_auto(GStrv) path = NULL;
	const gchar *dirs[] = { "~/my-plugins", "/env/two", NULL };
	g_autofree gchar *expanded = g_build_filename(g_get_home_dir(), "my-plugins", NULL);
	g_autofree gchar *config_dir = g_build_filename(g_get_user_config_dir(), "lattice", "plugins", NULL);
	g_autofree gchar *data_dir = g_build_filename(g_get_user_data_dir(), "lattice", "plugins", NULL);
	guint n;

	/* $LATTICE_PLUGINS_DIR (a ':' list) comes first, then plugins.dirs,
	 * then the config and data folders, /etc, then the system ones; a
	 * folder named twice is searched once */
	g_setenv("LATTICE_PLUGINS_DIR", "/env/one:/env/two:", TRUE);
	g_assert_true(lattice_config_set_string_list(config, "plugins.dirs", dirs, NULL));
	manager = lattice_plugin_manager_new(config);
	path = lattice_plugin_manager_get_search_path(manager);
	g_unsetenv("LATTICE_PLUGINS_DIR");
	n = g_strv_length(path);
	g_assert_cmpuint(n, >=, 7);
	g_assert_cmpstr(path[0], ==, "/env/one");
	g_assert_cmpstr(path[1], ==, "/env/two");
	g_assert_cmpstr(path[2], ==, expanded);
	g_assert_cmpstr(path[3], ==, config_dir);
	g_assert_cmpstr(path[4], ==, data_dir);
	g_assert_cmpstr(path[5], ==, "/etc/lattice/plugins");
	g_assert_cmpstr(path[n - 1], ==, "/usr/share/lattice/plugins");
}

/* a plugin higher on the path shadows one with the same id below it:
 * $LATTICE_PLUGINS_DIR over ~/.config over ~/.local/share */
static void
test_search_path_shadowing(void)
{
	g_autofree gchar *env_root = test_plugin_root("env-root");
	g_autofree gchar *config_root = g_build_filename(g_get_user_config_dir(), "lattice", "plugins", NULL);
	g_autofree gchar *data_root = g_build_filename(g_get_user_data_dir(), "lattice", "plugins", NULL);
	g_autofree gchar *a = write_plugin(env_root, "dup", "lua", "[]", "[]", "x = 1\n");
	g_autofree gchar *b = write_plugin(config_root, "dup", "lua", "[]", "[]", "x = 2\n");
	g_autofree gchar *c = write_plugin(config_root, "mine", "lua", "[]", "[]", "x = 3\n");
	g_autofree gchar *d = write_plugin(data_root, "mine", "lua", "[]", "[]", "x = 4\n");
	g_autofree gchar *e = write_plugin(data_root, "installed", "lua", "[]", "[]", "x = 5\n");
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	LatticePlugin *plugin;

	g_setenv("LATTICE_PLUGINS_DIR", env_root, TRUE);
	manager = lattice_plugin_manager_new(config);
	test_turn_on_all(manager);
	g_unsetenv("LATTICE_PLUGINS_DIR");

	plugin = lattice_plugin_manager_lookup(manager, "dup");
	g_assert_nonnull(plugin);
	g_assert_true(g_str_has_prefix(lattice_plugin_get_dir(plugin), env_root));
	plugin = lattice_plugin_manager_lookup(manager, "mine");
	g_assert_nonnull(plugin);
	g_assert_true(g_str_has_prefix(lattice_plugin_get_dir(plugin), config_root));
	plugin = lattice_plugin_manager_lookup(manager, "installed");
	g_assert_nonnull(plugin);
	g_assert_true(g_str_has_prefix(lattice_plugin_get_dir(plugin), data_root));
	(void)a;
	(void)b;
	(void)c;
	(void)d;
	(void)e;
}

/* hook names round-trip */
static void
test_hook_names(void)
{
	LatticePluginHook hook;

	g_assert_true(lattice_plugin_hook_from_string("before-send", &hook));
	g_assert_cmpint(hook, ==, LATTICE_PLUGIN_HOOK_BEFORE_SEND);
	g_assert_true(lattice_plugin_hook_from_string("message_received", &hook));
	g_assert_cmpint(hook, ==, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED);
	g_assert_false(lattice_plugin_hook_from_string("nope", &hook));
	g_assert_cmpstr(lattice_plugin_hook_to_string(LATTICE_PLUGIN_HOOK_TIMER), ==, "timer");
	g_assert_cmpstr(lattice_plugin_hook_get_function(LATTICE_PLUGIN_HOOK_ROOM_OPENED), ==, "on_room_opened");
	g_assert_true(lattice_plugin_capability_is_known("read_messages"));
	g_assert_false(lattice_plugin_capability_is_known("everything"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/plugin/manifest/valid", test_valid);
	g_test_add_func("/plugin/manifest/bad-ids", test_bad_ids);
	g_test_add_func("/plugin/manifest/unknown-runtime", test_unknown_runtime);
	g_test_add_func("/plugin/manifest/path-traversal", test_path_traversal);
	g_test_add_func("/plugin/manifest/symlink-escape", test_symlink_escape);
	g_test_add_func("/plugin/manifest/manifest-symlink", test_manifest_symlink);
	g_test_add_func("/plugin/manifest/malformed", test_malformed);
	g_test_add_func("/plugin/manager/discovery", test_discovery);
	g_test_add_func("/plugin/manager/disabled-globally", test_disabled_globally);
	g_test_add_func("/plugin/manager/grants", test_grants);
	g_test_add_func("/plugin/manager/search-path", test_search_path);
	g_test_add_func("/plugin/manager/search-path-shadowing", test_search_path_shadowing);
	g_test_add_func("/plugin/hook-names", test_hook_names);
	return g_test_run();
}
