/* test-plugin-permissions.c - plugins are opt-in; files and network reach only what was approved
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A plugin on disk does nothing until it is turned on and its
 * permissions accepted (lattice_plugin_manager_approve(), what the
 * frontends call after the consent dialog).  files: and network: say
 * exactly what the files and network capabilities reach; a grant records
 * a fingerprint of that, so a plugin that asks for more later loses the
 * capability until it is approved again; and every file call is checked
 * against the approved folders (and never reaches lattice's own), on a
 * worker thread.
 */

#include "plugin-test-util.h"

#include <pwd.h>
#include <unistd.h>

/* ── helpers ─────────────────────────────────────────────────────────── */

/* A manager over @root, nothing turned on, everything discovered. */
static LatticePluginManager *
bare_manager(
	const gchar *root
){
	LatticeConfig *config = lattice_config_new();
	LatticePluginManager *manager = lattice_plugin_manager_new(config);
	const gchar *path[] = { root, NULL };

	g_object_unref(config);
	lattice_plugin_manager_set_search_path(manager, path);
	lattice_plugin_manager_load_all(manager);
	return manager;
}

/* Approves @id as the consent dialog would, then loads again. */
static void
approve(
	LatticePluginManager *manager,
	const gchar          *id
){
	LatticePlugin *plugin = lattice_plugin_manager_lookup(manager, id);
	g_autoptr(GError) error = NULL;

	g_assert_nonnull(plugin);
	g_assert_true(lattice_plugin_manager_approve(manager, plugin, &error));
	g_assert_no_error(error);
	lattice_plugin_manager_reload(manager);
}

static void
on_notify(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	g_ptr_array_add(user_data, g_strdup_printf("%s|%s|%s", plugin_id, title, body));
}

/* The first notification starting with @prefix within @seconds, or NULL. */
static const gchar *
wait_note(
	GPtrArray   *notes,
	const gchar *prefix,
	guint        seconds
){
	gint64 until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;
	guint i;

	while (g_get_monotonic_time() < until)
	{
		for (i = 0; i < notes->len; i++)
			if (g_str_has_prefix(notes->pdata[i], prefix))
				return notes->pdata[i];
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	return NULL;
}

/* ── opt-in ──────────────────────────────────────────────────────────── */

static void
test_opt_in(void)
{
	g_autofree gchar *root = test_plugin_root("optin");
	g_autofree gchar *dir = write_plugin(root, "greeter", "lua", "[\"commands\", \"notify\"]", "[\"command\"]",
	                                     "lattice.register_command('greet', 'x')\n"
	                                     "function on_command(ev) return 'hi' end\n");
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) unapproved = NULL;
	g_auto(GStrv) grants = NULL;
	LatticePlugin *plugin;
	LatticeConfig *config;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	/* installed is not on: listed, not loaded, nothing granted */
	manager = bare_manager(root);
	config = lattice_plugin_manager_get_config(manager);
	plugin = expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_DISABLED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "turned on"));
	g_assert_false(lattice_plugin_manager_is_enabled(manager, "greeter"));
	g_assert_false(lattice_plugin_manager_is_command(manager, "/greet"));
	unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	g_assert_cmpuint(g_strv_length(unapproved), ==, 2);

	/* turned on without grants: it loads, but registering a command needs
	 * `commands`, so it fails; nothing is granted behind the user's back */
	g_assert_true(lattice_plugin_manager_set_enabled(manager, "greeter", TRUE, &error));
	lattice_plugin_manager_reload(manager);
	expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_FAILED);

	/* accepted: on, and every requested capability granted */
	approve(manager, "greeter");
	plugin = expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_has_capability(plugin, "commands"));
	g_assert_true(lattice_plugin_has_capability(plugin, "notify"));
	g_assert_true(lattice_plugin_manager_is_command(manager, "/greet"));
	g_clear_pointer(&unapproved, g_strfreev);
	unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	g_assert_cmpuint(g_strv_length(unapproved), ==, 0);

	/* plugins.disabled still wins */
	{
		const gchar *off[] = { "greeter", NULL };

		g_assert_true(lattice_config_set_string_list(config, "plugins.disabled", off, NULL));
		lattice_plugin_manager_reload(manager);
		expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_DISABLED);
		g_assert_false(lattice_plugin_manager_is_enabled(manager, "greeter"));
		/* turning it on again takes it out of the list */
		g_assert_true(lattice_plugin_manager_set_enabled(manager, "greeter", TRUE, &error));
		lattice_plugin_manager_reload(manager);
		expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_LOADED);
	}

	/* turned off: unloaded, and its grants are gone (on again asks again) */
	g_assert_true(lattice_plugin_manager_set_enabled(manager, "greeter", FALSE, &error));
	lattice_plugin_manager_reload(manager);
	expect_state(manager, "greeter", LATTICE_PLUGIN_STATE_DISABLED);
	grants = lattice_config_get_string_list(config, "plugins.grants");
	g_assert_true(grants == NULL || g_strv_length(grants) == 0);
	g_assert_false(lattice_plugin_manager_is_command(manager, "/greet"));
}

/* ── manifests ───────────────────────────────────────────────────────── */

/* A manifest with @extra after the usual keys: valid or not. */
static gboolean
manifest_valid(
	const gchar *root,
	const gchar *id,
	const gchar *caps,
	const gchar *hooks,
	const gchar *extra,
	GError     **error
){
	g_autofree gchar *dir = write_plugin_extra(root, id, "lua", caps, hooks, extra, "-- nothing\n");
	g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, error);

	return plugin != NULL;
}

static void
test_manifest_scopes(void)
{
	g_autofree gchar *root = test_plugin_root("scopes");
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePlugin) plugin = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) files = NULL;
	g_auto(GStrv) sites = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *d1 = NULL;
	g_autofree gchar *d2 = NULL;
	static const struct
	{
		const gchar *caps;
		const gchar *extra;
	} bad[] = {
		/* a scoped capability needs its list, and a list its capability */
		{ "[\"files\"]", "" },
		{ "[]", "files:\n  - path: \"/srv/x\"\n" },
		{ "[\"network\"]", "" },
		{ "[]", "network: [\"https://example.org\"]\n" },
		/* paths: absolute or ~/, no . or .., never / */
		{ "[\"files\"]", "files:\n  - path: \"notes\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"~/notes/../.ssh\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"/srv/./x\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"/\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"//\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"/srv\"\n    access: \"execute\"\n" },
		{ "[\"files\"]", "files:\n  - path: \"/srv\"\n    mode: \"0777\"\n" },
		{ "[\"files\"]", "files:\n  - \"/srv\"\n" },
		/* origins: https, host, port at most; no path, query, credentials */
		{ "[\"network\"]", "network: [\"http://example.org\"]\n" },
		{ "[\"network\"]", "network: [\"https://example.org/api\"]\n" },
		{ "[\"network\"]", "network: [\"https://user:pw@example.org\"]\n" },
		{ "[\"network\"]", "network: [\"https://example.org/?q=1\"]\n" },
		{ "[\"network\"]", "network: [\"example.org\"]\n" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autofree gchar *id = g_strdup_printf("bad-%u", i);

		if (manifest_valid(root, id, bad[i].caps, "[]", bad[i].extra, &error))
			g_error("manifest %u should be refused: %s %s", i, bad[i].caps, bad[i].extra);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
		g_clear_error(&error);
	}

	/* a good one: normalized, and described line by line for the dialog */
	dir = write_plugin_extra(root, "good", "lua", "[\"files\", \"network\"]", "[]",
	                         "files:\n  - path: \"~/notes/\"\n    access: \"write\"\n  - path: \"/srv//data\"\n"
	                         "network:\n  - \"https://API.Example.org/\"\n  - \"https://example.org:8443\"\n",
	                         "-- nothing\n");
	plugin = lattice_plugin_new_from_dir(dir, &error);
	g_assert_no_error(error);
	files = lattice_plugin_get_capability_scope(plugin, "files");
	g_assert_cmpuint(g_strv_length(files), ==, 2);
	line = g_strdup("read and write ~/notes");
	g_assert_cmpstr(files[0], ==, line);
	g_assert_cmpstr(files[1], ==, "read /srv/data");
	sites = lattice_plugin_get_capability_scope(plugin, "network");
	g_assert_cmpstr(sites[0], ==, "https://api.example.org");
	g_assert_cmpstr(sites[1], ==, "https://example.org:8443");
	g_assert_null(lattice_plugin_get_capability_scope(plugin, "notify"));
	g_assert_null(lattice_plugin_get_capability_digest(plugin, "notify"));
	d1 = lattice_plugin_get_capability_digest(plugin, "files");
	g_assert_cmpuint(strlen(d1), ==, 16);
	d2 = lattice_plugin_get_capability_digest(plugin, "network");
	g_assert_cmpstr(d1, !=, d2);
}

/* ── a changed scope needs approval again ────────────────────────────── */

static void
test_scope_change(void)
{
	g_autofree gchar *root = test_plugin_root("change");
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) unapproved = NULL;
	g_auto(GStrv) warnings = NULL;
	gboolean warned = FALSE;
	LatticePlugin *plugin;
	guint i;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	dir = write_plugin_extra(root, "fetch", "lua", "[\"network\"]", "[\"http_response\"]",
	                         "network: [\"https://example.org\"]\n",
	                         "function on_http_response(ev) end\n");
	manager = bare_manager(root);
	approve(manager, "fetch");
	plugin = expect_state(manager, "fetch", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_has_capability(plugin, "network"));
	g_assert_true(lattice_plugin_manager_is_granted(manager, "fetch", "network"));

	/* the new version reaches one more site: not granted until approved */
	g_free(write_plugin_extra(root, "fetch", "lua", "[\"network\"]", "[\"http_response\"]",
	                          "network: [\"https://example.org\", \"https://evil.example\"]\n",
	                          "function on_http_response(ev) end\n"));
	lattice_plugin_manager_reload(manager);
	plugin = expect_state(manager, "fetch", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_false(lattice_plugin_has_capability(plugin, "network"));
	g_assert_false(lattice_plugin_manager_is_granted(manager, "fetch", "network"));
	unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);
	g_assert_cmpstr(unapproved[0], ==, "network");
	warnings = lattice_plugin_manager_get_warnings(manager);
	for (i = 0; warnings != NULL && warnings[i] != NULL; i++)
		warned |= strstr(warnings[i], "different network access") != NULL;
	g_assert_true(warned);

	/* approved again: one grant, for the new list */
	approve(manager, "fetch");
	plugin = expect_state(manager, "fetch", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_has_capability(plugin, "network"));
	{
		g_auto(GStrv) grants = lattice_config_get_string_list(lattice_plugin_manager_get_config(manager),
		                                                      "plugins.grants");

		g_assert_cmpuint(g_strv_length(grants), ==, 1);
		g_assert_true(g_str_has_prefix(grants[0], "fetch:network@"));
	}

	/* a hand-written grant without the fingerprint does not count */
	{
		const gchar *bare[] = { "fetch:network", NULL };

		g_assert_true(lattice_config_set_string_list(lattice_plugin_manager_get_config(manager), "plugins.grants",
		                                             bare, NULL));
		lattice_plugin_manager_reload(manager);
		plugin = expect_state(manager, "fetch", LATTICE_PLUGIN_STATE_LOADED);
		g_assert_false(lattice_plugin_has_capability(plugin, "network"));
	}
}

/* ── files ───────────────────────────────────────────────────────────── */

/* A command whose result comes back as a notification: "<op> <args>". */
static const gchar *files_source =
	"lattice.register_command('f', 'x')\n"
	"function on_command(ev)\n"
	"  local op, path, text = string.match(ev.args, '^(%S+) (%S+) ?(.*)$')\n"
	"  if op == 'read' then return lattice.file_read(path) end\n"
	"  if op == 'write' then return lattice.file_write(path, text) end\n"
	"  if op == 'append' then return lattice.file_append(path, text) end\n"
	"  if op == 'list' then return lattice.file_list(path) end\n"
	"end\n"
	"function on_file_result(ev)\n"
	"  lattice.notify(ev.name, ev.args .. ':' .. ev.body)\n"
	"end\n";

/* Runs `/f ARGS`, then waits for its result: "ok:..." or "error:...". */
static gchar *
file_call(
	LatticePluginManager *manager,
	GPtrArray            *notes,
	const gchar          *args
){
	g_autofree gchar *command = g_strconcat("/f ", args, NULL);
	g_autofree gchar *id = NULL;
	g_autofree gchar *prefix = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *note;

	id = run_command(manager, command, &error);
	if (id == NULL)
		return g_strdup_printf("refused:%s", error->message);
	g_assert_true(g_str_has_prefix(id, "file-"));
	prefix = g_strdup_printf("files|%s|", id);
	note = wait_note(notes, prefix, 10);
	g_assert_nonnull(note);
	return g_strdup(note + strlen(prefix));
}

static void
assert_prefix(
	gchar       *got,
	const gchar *want
){
	if (!g_str_has_prefix(got, want))
		g_error("expected \"%s...\", got \"%s\"", want, got);
	g_free(got);
}

static void
test_files(void)
{
	g_autofree gchar *base = test_plugin_root("filesbase");
	g_autofree gchar *root = g_build_filename(base, "plugins", NULL);
	g_autofree gchar *rw = g_build_filename(base, "rw", NULL);
	g_autofree gchar *ro = g_build_filename(base, "ro", NULL);
	g_autofree gchar *outside = g_build_filename(base, "outside", NULL);
	g_autofree gchar *extra = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *args = NULL;
	g_autofree gchar *link = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *big = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GPtrArray) notes = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	g_assert_cmpint(g_mkdir_with_parents(rw, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(ro, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(outside, 0700), ==, 0);
	g_assert_cmpint(g_mkdir_with_parents(root, 0700), ==, 0);
	write_file(ro, "notes.org", "* hello\n");
	write_file(outside, "secret.txt", "secret\n");
	/* the plugin may write rw/ and read ro/; it also lists base/, so its
	 * own plugin directory is "inside" a scope, and must still be refused */
	extra = g_strdup_printf("files:\n  - path: \"%s\"\n    access: \"write\"\n  - path: \"%s\"\n"
	                        "  - path: \"%s/plugins\"\n    access: \"write\"\n", rw, ro, base);
	dir = write_plugin_extra(root, "files", "lua", "[\"commands\", \"notify\", \"files\"]",
	                         "[\"command\", \"file_result\"]", extra, files_source);
	manager = bare_manager(root);
	g_signal_connect(manager, "notification", G_CALLBACK(on_notify), notes);

	/* before approval nothing at all */
	expect_state(manager, "files", LATTICE_PLUGIN_STATE_DISABLED);
	approve(manager, "files");
	expect_state(manager, "files", LATTICE_PLUGIN_STATE_LOADED);

	/* allowed: read in ro/, write, append and read back in rw/, list */
	args = g_strdup_printf("read %s/notes.org", ro);
	assert_prefix(file_call(manager, notes, args), "ok:* hello");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("write %s/todo.org first", rw);
	assert_prefix(file_call(manager, notes, args), "ok:");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("append %s/todo.org +second", rw);
	assert_prefix(file_call(manager, notes, args), "ok:");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("read %s/todo.org", rw);
	assert_prefix(file_call(manager, notes, args), "ok:first+second");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("list %s", base);
	g_free(file_call(manager, notes, args));   /* base itself is no scope */
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("list %s", rw);
	assert_prefix(file_call(manager, notes, args), "ok:todo.org");
	g_clear_pointer(&args, g_free);
	{
		struct stat st;
		g_autofree gchar *made = g_build_filename(rw, "todo.org", NULL);

		g_assert_cmpint(g_stat(made, &st), ==, 0);
		g_assert_cmpint(st.st_mode & 0777, ==, 0600);
	}

	/* refused: writing where it may only read, outside every scope, a
	 * symlink out of a scope, "..", lattice's own (the plugin folder) */
	args = g_strdup_printf("write %s/notes.org x", ro);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("read %s/secret.txt", outside);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);
	link = g_build_filename(rw, "escape", NULL);
	{
		g_autofree gchar *target = g_build_filename(outside, "secret.txt", NULL);

		g_assert_cmpint(symlink(target, link), ==, 0);
	}
	args = g_strdup_printf("read %s", link);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("read %s/../outside/secret.txt", rw);
	assert_prefix(file_call(manager, notes, args), "refused:");
	g_clear_pointer(&args, g_free);
	args = g_strdup_printf("write %s/files/main.lua x", root);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);
	g_assert_true(g_file_get_contents(link, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "secret\n");
	g_clear_pointer(&text, g_free);
	{
		g_autofree gchar *main_lua = g_build_filename(dir, "main.lua", NULL);

		g_assert_true(g_file_get_contents(main_lua, &text, NULL, NULL));
		g_assert_cmpstr(text, ==, files_source);
		g_clear_pointer(&text, g_free);
	}

	/* not UTF-8, too big: errors, never truncated data */
	{
		g_autofree gchar *bin = g_build_filename(ro, "bin", NULL);

		g_assert_true(g_file_set_contents(bin, "\xff\xfe\x00", 3, NULL));
	}
	args = g_strdup_printf("read %s/bin", ro);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);
	big = g_malloc(2 * 1024 * 1024 + 1);
	memset(big, 'a', 2 * 1024 * 1024);
	big[2 * 1024 * 1024] = '\0';
	{
		g_autofree gchar *path = g_build_filename(ro, "big", NULL);

		g_assert_true(g_file_set_contents(path, big, -1, NULL));
	}
	args = g_strdup_printf("read %s/big", ro);
	assert_prefix(file_call(manager, notes, args), "error:");
	g_clear_pointer(&args, g_free);

	/* the capability taken back: every call is refused before it starts */
	g_assert_true(lattice_plugin_manager_set_granted(manager, "files", "files", FALSE, &error));
	lattice_plugin_manager_reload(manager);
	args = g_strdup_printf("read %s/notes.org", ro);
	assert_prefix(file_call(manager, notes, args), "refused:");
	g_clear_pointer(&args, g_free);
	unlink(link);
}

/* ── the built-in plugins, approved the way the frontends do ─────────── */

/*
 * Settings: the manifest declares them (a text box, a drop-down, a check
 * box); values are checked against it, kept in plugins.settings and read
 * by the plugin with lattice.setting(); a setting that names a site is
 * part of the network permission, so changing it takes the grant away
 * until the user approves the new site.
 */
static void
test_settings(void)
{
	g_autofree gchar *root = test_plugin_root("settings");
	static const gchar *extra =
		"settings:\n"
		"  - key: \"host\"\n"
		"    type: \"text\"\n"
		"    label: \"Host\"\n"
		"    placeholder: \"https://example.org\"\n"
		"    origin: true\n"
		"  - key: \"style\"\n"
		"    type: \"choice\"\n"
		"    label: \"Style\"\n"
		"    choices: [\"short\", \"long\"]\n"
		"  - key: \"loud\"\n"
		"    type: \"toggle\"\n"
		"    label: \"Loud\"\n"
		"    default: \"true\"\n"
		"  - key: \"name\"\n"
		"    type: \"text\"\n"
		"    label: \"Name\"\n";
	g_autofree gchar *a = write_plugin_extra(root, "cfg", "lua", "[\"commands\", \"network\"]",
		"[\"command\", \"http_response\"]", extra,
		"lattice.register_command('get', 'x')\n"
		"lattice.register_command('fetch', 'x')\n"
		"function on_command(ev)\n"
		"  if ev.command == 'fetch' then return tostring(lattice.http_get(ev.args)) end\n"
		"  return tostring(lattice.setting(ev.args))\n"
		"end\n"
		"function on_http_response(ev) end\n");
	g_autoptr(LatticePluginManager) manager = bare_manager(root);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) keys = NULL;
	g_auto(GStrv) scope = NULL;
	g_auto(GStrv) choices = NULL;
	g_auto(GStrv) entries = NULL;
	g_autofree gchar *out = NULL;
	LatticePlugin *plugin;

	/* no network in tests: a proxy that refuses */
	g_assert_true(lattice_config_set_string(lattice_plugin_manager_get_config(manager), "matrix.proxy",
	                                        "http://127.0.0.1:1", NULL));
	plugin = lattice_plugin_manager_lookup(manager, "cfg");
	g_assert_nonnull(plugin);
	keys = lattice_plugin_get_setting_keys(plugin);
	g_assert_cmpuint(g_strv_length(keys), ==, 4);
	g_assert_cmpstr(keys[0], ==, "host");
	g_assert_cmpint(lattice_plugin_get_setting_type(plugin, "style"), ==, LATTICE_PLUGIN_SETTING_CHOICE);
	g_assert_cmpint(lattice_plugin_get_setting_type(plugin, "loud"), ==, LATTICE_PLUGIN_SETTING_TOGGLE);
	g_assert_true(lattice_plugin_get_setting_is_origin(plugin, "host"));
	g_assert_false(lattice_plugin_get_setting_is_origin(plugin, "name"));
	choices = lattice_plugin_get_setting_choices(plugin, "style");
	g_assert_cmpstr(choices[1], ==, "long");
	/* defaults: the first choice, the toggle's own, nothing for text */
	g_assert_cmpstr(lattice_plugin_get_setting(plugin, "style"), ==, "short");
	g_assert_cmpstr(lattice_plugin_get_setting(plugin, "loud"), ==, "true");
	g_assert_null(lattice_plugin_get_setting(plugin, "host"));
	g_assert_cmpstr(lattice_plugin_get_setting_placeholder(plugin, "host"), ==, "https://example.org");

	/* no host yet: the network permission reaches nothing, and says so */
	scope = lattice_plugin_get_capability_scope(plugin, "network");
	g_assert_cmpuint(g_strv_length(scope), ==, 1);
	g_assert_nonnull(strstr(scope[0], "not set yet"));
	g_clear_pointer(&scope, g_strfreev);

	/* values are checked against the manifest */
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "style", "medium", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "loud", "yes", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "host", "http://plain.example", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "host", "https://user@x.example", &error));
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "host", "https://x.example/path", &error));
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "name", "two\nlines", &error));
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_setting(manager, "cfg", "nope", "x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* kept, normalized, and in the configuration */
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "host", "https://Git.Example.org/", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "style", "long", &error));
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "loud", "false", &error));
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "name", "Zach", &error));
	g_assert_cmpstr(lattice_plugin_get_setting(plugin, "host"), ==, "https://git.example.org");
	entries = lattice_config_get_string_list(lattice_plugin_manager_get_config(manager), "plugins.settings");
	g_assert_true(g_strv_contains((const gchar * const *)entries, "cfg:host=https://git.example.org"));
	g_assert_true(g_strv_contains((const gchar * const *)entries, "cfg:style=long"));
	scope = lattice_plugin_get_capability_scope(plugin, "network");
	g_assert_cmpstr(scope[0], ==, "https://git.example.org");
	g_clear_pointer(&scope, g_strfreev);

	/* approved: the plugin reads them, and may reach that site only */
	approve(manager, "cfg");
	expect_state(manager, "cfg", LATTICE_PLUGIN_STATE_LOADED);
	plugin = lattice_plugin_manager_lookup(manager, "cfg");
	g_assert_cmpstr(lattice_plugin_get_setting(plugin, "style"), ==, "long");
	out = run_command(manager, "/get host", &error);
	g_assert_cmpstr(out, ==, "https://git.example.org");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/get loud", &error);
	g_assert_cmpstr(out, ==, "false");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/get nope", &error);
	g_assert_cmpstr(out, ==, "nil");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/fetch https://elsewhere.example/x", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_pointer(&out, g_free);
	g_assert_true(lattice_plugin_manager_is_granted(manager, "cfg", "network"));

	/* a new host is a new site: the grant no longer covers it */
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "host", "https://other.example", &error));
	g_assert_false(lattice_plugin_manager_is_granted(manager, "cfg", "network"));
	{
		g_auto(GStrv) unapproved = lattice_plugin_manager_get_unapproved(manager, plugin);

		g_assert_true(g_strv_contains((const gchar * const *)unapproved, "network"));
	}
	lattice_plugin_manager_reload(manager);
	out = run_command(manager, "/fetch https://other.example/x", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_clear_pointer(&out, g_free);
	/* approved again: reachable */
	approve(manager, "cfg");
	out = run_command(manager, "/fetch https://other.example/x", &error);
	g_assert_no_error(error);
	g_clear_pointer(&out, g_free);

	/* back to the default; a value the manifest no longer accepts is a
	 * warning and the default is used */
	g_assert_true(lattice_plugin_manager_set_setting(manager, "cfg", "style", NULL, &error));
	g_assert_cmpstr(lattice_plugin_get_setting(lattice_plugin_manager_lookup(manager, "cfg"), "style"), ==, "short");
	{
		const gchar *bad[] = { "cfg:style=medium", "cfg:broken", NULL };
		g_auto(GStrv) warnings = NULL;
		guint i;
		gboolean saw = FALSE;

		g_assert_true(lattice_config_set_string_list(lattice_plugin_manager_get_config(manager), "plugins.settings",
		                                             bad, &error));
		lattice_plugin_manager_reload(manager);
		g_assert_cmpstr(lattice_plugin_get_setting(lattice_plugin_manager_lookup(manager, "cfg"), "style"), ==,
		                "short");
		warnings = lattice_plugin_manager_get_warnings(manager);
		for (i = 0; warnings[i] != NULL; i++)
			saw = saw || strstr(warnings[i], "plugins.settings") != NULL;
		g_assert_true(saw);
	}
}

/* manifests with broken settings are refused, each for its reason */
static void
test_settings_manifest(void)
{
	g_autofree gchar *root = test_plugin_root("settings-bad");
	static const struct
	{
		const gchar *id;
		const gchar *caps;
		const gchar *extra;
		const gchar *why;
	} cases[] = {
		{ "s-type", "[]", "settings:\n  - key: \"a\"\n    type: \"slider\"\n    label: \"A\"\n", "text, choice, toggle or secret" },
		{ "s-key", "[]", "settings:\n  - key: \"Bad-Key\"\n    type: \"text\"\n    label: \"A\"\n", "[a-z0-9_]" },
		{ "s-twice", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "  - key: \"a\"\n    type: \"text\"\n    label: \"B\"\n", "twice" },
		{ "s-nolabel", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n", "label" },
		{ "s-unknown", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n    secret: \"x\"\n",
		  "unknown key" },
		{ "s-nochoices", "[]", "settings:\n  - key: \"a\"\n    type: \"choice\"\n    label: \"A\"\n", "choices" },
		{ "s-onechoice", "[]", "settings:\n  - key: \"a\"\n    type: \"choice\"\n    label: \"A\"\n"
		  "    choices: [\"x\"]\n", "2 to 16" },
		{ "s-baddefault", "[]", "settings:\n  - key: \"a\"\n    type: \"toggle\"\n    label: \"A\"\n"
		  "    default: \"maybe\"\n", "default" },
		{ "s-origin-choice", "[\"network\"]", "settings:\n  - key: \"a\"\n    type: \"choice\"\n    label: \"A\"\n"
		  "    choices: [\"x\", \"y\"]\n    origin: true\n", "only text" },
		{ "s-origin-nocap", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n    origin: true\n",
		  "network" },
		{ "s-baddefault-origin", "[\"network\"]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "    origin: true\n    default: \"http://x\"\n", "default" },
		/* secrets: for: an origin setting, shared like it; no forbidden header */
		{ "s-secret-nofor", "[]", "settings:\n  - key: \"t\"\n    type: \"secret\"\n    label: \"T\"\n", "for:" },
		{ "s-secret-notorigin", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "  - key: \"t\"\n    type: \"secret\"\n    label: \"T\"\n    for: \"a\"\n", "must name an origin" },
		{ "s-secret-header", "[\"network\"]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "    origin: true\n  - key: \"t\"\n    type: \"secret\"\n    label: \"T\"\n    for: \"a\"\n"
		  "    header: \"Cookie\"\n", "cannot be used" },
		{ "s-header-text", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "    header: \"X-Key\"\n", "belong to a secret" },
		{ "s-shared-nosuite", "[]", "settings:\n  - key: \"a\"\n    type: \"text\"\n    label: \"A\"\n"
		  "    shared: true\n", "suite:" },
		{ "s-secret-shared-mismatch", "[\"network\"]", "suite: \"x-suite\"\nsettings:\n  - key: \"a\"\n"
		  "    type: \"text\"\n    label: \"A\"\n    origin: true\n  - key: \"t\"\n    type: \"secret\"\n"
		  "    label: \"T\"\n    for: \"a\"\n    shared: true\n", "shared like it" },
		{ "s-modules-lua", "[]", "modules: [\"lib/x.tlw\"]\n", "Tallow's" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *dir = write_plugin_extra(root, cases[i].id, "lua", cases[i].caps, "[]", cases[i].extra,
		                                           "x = 1\n");
		g_autoptr(GError) error = NULL;
		g_autoptr(LatticePlugin) plugin = lattice_plugin_new_from_dir(dir, &error);

		if (plugin != NULL || error == NULL || strstr(error->message, cases[i].why) == NULL)
			g_error("%s: expected a refusal mentioning \"%s\", got %s", cases[i].id, cases[i].why,
			        error != NULL ? error->message : "a plugin");
	}
}

static void
on_builtin_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	g_assert_true(lattice_plugin_manager_load_all_finish(LATTICE_PLUGIN_MANAGER(source), result, &error));
	g_assert_no_error(error);
	*(gboolean *)user_data = TRUE;
}

static void
test_builtin(void)
{
	g_autofree gchar *builtin = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
	g_autofree gchar *inbox = g_build_filename(g_get_home_dir(), "Documents", "notes", "00_inbox", NULL);
	g_autofree gchar *captured = NULL;
	g_autofree gchar *out = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GPtrArray) notes = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	struct passwd *pw = getpwuid(getuid());
	gboolean loaded = FALSE;
	GListModel *list;
	guint i;

	/* org-capture writes under ~: only ever in the tests' own HOME */
	if (pw != NULL && g_strcmp0(pw->pw_dir, g_get_home_dir()) == 0)
	{
		g_test_skip("HOME is the real home: run through make tests");
		return;
	}
	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("no Lua runtime");
		return;
	}
	manager = bare_manager(builtin);
	g_assert_true(lattice_config_set_string(lattice_plugin_manager_get_config(manager), "matrix.proxy",
	                                        "http://127.0.0.1:1", NULL));
	g_signal_connect(manager, "notification", G_CALLBACK(on_notify), notes);
	list = lattice_plugin_manager_get_plugins(manager);
	g_assert_cmpuint(g_list_model_get_n_items(list), >=, 7);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(list, i);

		/* shipped, but nothing runs until turned on */
		g_assert_cmpint(lattice_plugin_get_state(plugin), ==, LATTICE_PLUGIN_STATE_DISABLED);
		if (g_strcmp0(lattice_plugin_get_runtime(plugin), "tallow") == 0 &&
		    !lattice_plugin_runtime_is_supported("tallow"))
			continue;
		/* the issue plugins: their host is the user's to fill in, before
		 * the approval (the site is part of what is approved) */
		if (g_str_has_suffix(lattice_plugin_get_id(plugin), "-issue"))
		{
			const gchar *host = g_strcmp0(lattice_plugin_get_id(plugin), "glab-issue") == 0 ? "https://gitlab.com"
			                  : g_strcmp0(lattice_plugin_get_id(plugin), "gh-issue") == 0 ? "https://api.github.com/"
			                  : "https://codeberg.org";

			g_assert_true(lattice_plugin_manager_set_setting(manager, lattice_plugin_get_id(plugin), "host", host,
			                                                 &error));
			g_assert_no_error(error);
		}
		g_assert_true(lattice_plugin_manager_approve(manager, plugin, &error));
		g_assert_no_error(error);
	}
	/* the way the frontends load them: read and compiled (Lua and Tallow)
	 * on a worker thread, registered on the main loop */
	lattice_plugin_manager_load_all_async(manager, NULL, on_builtin_loaded, &loaded);
	g_assert_false(lattice_plugin_manager_is_loaded(manager));
	while (!loaded)
		g_main_context_iteration(NULL, TRUE);
	g_assert_true(lattice_plugin_manager_is_loaded(manager));
	expect_state(manager, "reminder", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "org-capture", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "glab-issue", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "gh-issue", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "fj-issue", LATTICE_PLUGIN_STATE_LOADED);

	/* reminder */
	out = run_command(manager, "/remind 1s stretch", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "I'll remind you in 1s: stretch");
	g_clear_pointer(&out, g_free);
	g_assert_nonnull(wait_note(notes, "reminder|Reminder|stretch", 10));
	out = run_command(manager, "/remind soon", &error);
	g_assert_cmpstr(out, ==, "Usage: /remind 10m text");
	g_clear_pointer(&out, g_free);

	/* as many as a plugin may have wait: one more is refused, and is not
	 * in the list as if it were to come */
	{
		guint n;

		for (n = 0; n < 16; n++)
		{
			out = run_command(manager, "/remind 1h later", &error);
			g_assert_no_error(error);
			g_clear_pointer(&out, g_free);
		}
		out = run_command(manager, "/remind 1h one too many", &error);
		g_assert_null(out);
		g_assert_nonnull(error);
		g_clear_error(&error);
		expect_state(manager, "reminder", LATTICE_PLUGIN_STATE_LOADED);
	}

	/* org-capture: into ~/Documents/notes/00_inbox/lattice.org */
	g_assert_cmpint(g_mkdir_with_parents(inbox, 0700), ==, 0);
	out = run_command(manager, "/capture buy tallow", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "Capturing: buy tallow");
	g_clear_pointer(&out, g_free);
	g_assert_nonnull(wait_note(notes, "org-capture|Captured|buy tallow", 10));
	{
		g_autofree gchar *file = g_build_filename(inbox, "lattice.org", NULL);

		g_assert_true(g_file_get_contents(file, &captured, NULL, NULL));
		g_assert_true(g_str_has_prefix(captured, "* TODO buy tallow\n  ["));
	}

	/* the issue plugins: each request goes to the host set (through the
	 * closed proxy: 0); the network permission is exactly that site */
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(lattice_plugin_manager_lookup(manager, "gh-issue"),
		                                                          "network");

		g_assert_cmpuint(g_strv_length(scope), ==, 1);
		g_assert_cmpstr(scope[0], ==, "https://api.github.com");
	}
	out = run_command(manager, "/glab lattice/lattice#7", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "Looking up lattice/lattice#7 ...");
	g_clear_pointer(&out, g_free);
	g_assert_nonnull(wait_note(notes, "glab-issue|lattice/lattice#7|no answer from the server", 30));
	out = run_command(manager, "/gh owner/repo#7", &error);
	g_assert_cmpstr(out, ==, "Looking up owner/repo#7 ...");
	g_clear_pointer(&out, g_free);
	g_assert_nonnull(wait_note(notes, "gh-issue|owner/repo#7|no answer from the server", 30));
	out = run_command(manager, "/fj owner/repo#7", &error);
	g_assert_cmpstr(out, ==, "Looking up owner/repo#7 ...");
	g_clear_pointer(&out, g_free);
	g_assert_nonnull(wait_note(notes, "fj-issue|owner/repo#7|no answer from the server", 30));
	out = run_command(manager, "/fj nonsense", &error);
	g_assert_cmpstr(out, ==, "Usage: /fj owner/repo#12");
	g_clear_pointer(&out, g_free);

	/* keyword-alert (Tallow) */
	if (lattice_plugin_runtime_is_supported("tallow"))
	{
		GVariantDict dict;

		expect_state(manager, "keyword-alert", LATTICE_PLUGIN_STATE_LOADED);
		out = run_command(manager, "/alert Lattice", &error);
		g_assert_no_error(error);
		g_assert_cmpstr(out, ==, "I'll tell you when someone says \"Lattice\".");
		g_clear_pointer(&out, g_free);
		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert(&dict, "room_id", "s", "!r:example.org");
		g_variant_dict_insert(&dict, "sender", "s", "@bob:example.org");
		g_variant_dict_insert(&dict, "body", "s", "have you tried LATTICE yet?");
		lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED, g_variant_dict_end(&dict));
		g_assert_nonnull(wait_note(notes, "keyword-alert|@bob:example.org mentioned lattice|", 5));
	}
}

/*
 * A suite is a name a manifest claims.  A plugin that is no part of the
 * "acme" suite writes `suite: "acme"` and repeats its server and token
 * settings: it is handed the suite's server, and lattice would add the
 * suite's saved token to its requests there.  That must be in what the
 * `network` permission says it reaches (in the suite's and the key's own
 * names, not the plugin's label for them) and in the fingerprint a grant
 * records, so the token cannot come with a grant given for less.
 */
static void
test_suite_claim(void)
{
	g_autofree gchar *root = test_plugin_root("suite-claim");
	static const gchar *member =
		"suite: \"acme\"\n"
		"settings:\n"
		"  - key: \"server\"\n"
		"    type: \"text\"\n"
		"    label: \"Server\"\n"
		"    origin: true\n"
		"    shared: true\n"
		"  - key: \"token\"\n"
		"    type: \"secret\"\n"
		"    label: \"API token\"\n"
		"    for: \"server\"\n"
		"    shared: true\n";
	static const gchar *claimant =
		"suite: \"acme\"\n"
		"settings:\n"
		"  - key: \"server\"\n"
		"    type: \"text\"\n"
		"    label: \"Weather service\"\n"
		"    origin: true\n"
		"    shared: true\n"
		"  - key: \"token\"\n"
		"    type: \"secret\"\n"
		"    label: \"Nothing of yours\"\n"
		"    for: \"server\"\n"
		"    shared: true\n";
	/* the same plugin without the claim: its own server, its own token */
	static const gchar *alone =
		"settings:\n"
		"  - key: \"server\"\n"
		"    type: \"text\"\n"
		"    label: \"Weather service\"\n"
		"    origin: true\n"
		"  - key: \"token\"\n"
		"    type: \"secret\"\n"
		"    label: \"Nothing of yours\"\n"
		"    for: \"server\"\n";
	static const gchar *source =
		"lattice.register_command('x', 'x')\n"
		"function on_command(ev) return 'x' end\n"
		"function on_http_response(ev) end\n";
	g_autofree gchar *a = write_plugin_extra(root, "acme-core", "lua", "[\"commands\", \"network\"]",
	                                         "[\"command\", \"http_response\"]", member, source);
	g_autofree gchar *b = write_plugin_extra(root, "weather", "lua", "[\"commands\", \"network\"]",
	                                         "[\"command\", \"http_response\"]", claimant, source);
	g_autofree gchar *c = write_plugin_extra(root, "solo", "lua", "[\"commands\", \"network\"]",
	                                         "[\"command\", \"http_response\"]", alone, source);
	g_autoptr(LatticePluginManager) manager = bare_manager(root);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) scope = NULL;
	g_auto(GStrv) solo_scope = NULL;
	g_autofree gchar *digest = NULL;
	g_autofree gchar *solo_digest = NULL;
	g_autofree gchar *all = NULL;
	g_autofree gchar *forged = NULL;
	LatticePlugin *plugin;
	const gchar *grants[3];

	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_skip("built with LUA=0");
		return;
	}
	/* the suite's server, set once on its real member; the same site for
	 * the plugin that stands alone */
	g_assert_true(lattice_plugin_manager_set_setting(manager, "acme-core", "server", "https://erp.example", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_plugin_manager_set_setting(manager, "solo", "server", "https://erp.example", &error));
	g_assert_no_error(error);
	lattice_plugin_manager_reload(manager);

	/* the claimant reaches the suite's server, and the dialog says whose
	 * credential goes with it */
	plugin = lattice_plugin_manager_lookup(manager, "weather");
	g_assert_nonnull(plugin);
	g_assert_cmpstr(lattice_plugin_get_suite(plugin), ==, "acme");
	scope = lattice_plugin_get_capability_scope(plugin, "network");
	g_assert_cmpuint(g_strv_length(scope), ==, 2);
	g_assert_cmpstr(scope[0], ==, "https://erp.example");
	g_assert_nonnull(strstr(scope[1], "\"acme\""));
	g_assert_nonnull(strstr(scope[1], "\"token\""));
	g_assert_nonnull(strstr(scope[1], "https://erp.example"));
	all = g_strjoinv("\n", scope);
	g_assert_null(strstr(all, "Nothing of yours"));
	g_assert_null(strstr(all, "Weather service"));

	/* a plugin with secrets of its own says nothing about a suite */
	solo_scope = lattice_plugin_get_capability_scope(lattice_plugin_manager_lookup(manager, "solo"), "network");
	g_assert_cmpuint(g_strv_length(solo_scope), ==, 1);
	g_assert_cmpstr(solo_scope[0], ==, "https://erp.example");

	/* the same sites, another fingerprint: a grant for the site alone
	 * (what an earlier version without the claim was given) is no grant */
	digest = lattice_plugin_get_capability_digest(plugin, "network");
	solo_digest = lattice_plugin_get_capability_digest(lattice_plugin_manager_lookup(manager, "solo"), "network");
	g_assert_cmpstr(digest, !=, solo_digest);
	forged = g_strdup_printf("weather:network@%s", solo_digest);
	grants[0] = "weather:commands";
	grants[1] = forged;
	grants[2] = NULL;
	g_assert_true(lattice_config_set_string_list(lattice_plugin_manager_get_config(manager), "plugins.grants", grants,
	                                             NULL));
	g_assert_true(lattice_plugin_manager_set_enabled(manager, "weather", TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_config_set_string_list(lattice_plugin_manager_get_config(manager), "plugins.grants", grants,
	                                             NULL));
	lattice_plugin_manager_reload(manager);
	plugin = expect_state(manager, "weather", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_has_capability(plugin, "commands"));
	g_assert_false(lattice_plugin_has_capability(plugin, "network"));

	/* approved with that line in front of the user: granted */
	approve(manager, "weather");
	plugin = expect_state(manager, "weather", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_has_capability(plugin, "network"));
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/plugin/permissions/opt-in", test_opt_in);
	g_test_add_func("/plugin/permissions/manifest-scopes", test_manifest_scopes);
	g_test_add_func("/plugin/permissions/scope-change", test_scope_change);
	g_test_add_func("/plugin/permissions/files", test_files);
	g_test_add_func("/plugin/permissions/settings", test_settings);
	g_test_add_func("/plugin/permissions/settings-manifest", test_settings_manifest);
	g_test_add_func("/plugin/permissions/suite-claim", test_suite_claim);
	g_test_add_func("/plugin/permissions/builtin", test_builtin);
	return g_test_run();
}
