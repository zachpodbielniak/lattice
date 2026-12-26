/* test-plugin-suet.c - Tallow plugins on the sandboxed suet VM
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The same guarantees as the Lua runtime: no file, network, process or
 * environment access, a step budget, host functions gated by lattice
 * capabilities, and failures isolated to the plugin.  Skipped cleanly
 * when liblattice was built with SUET=0.
 */

#include "plugin-test-util.h"

static gboolean
have_suet(void)
{
	if (lattice_plugin_runtime_is_supported("tallow"))
		return TRUE;
	g_test_skip("built with SUET=0");
	return FALSE;
}

/*
 * The escape plugin: fs and exec are fallible in Tallow, so the plugin
 * gets the refusal as an error value and reports it; env and GIR calls
 * cannot fail, so suet ends the call (and lattice disables the plugin).
 */
static const gchar *escape_source =
	"import lattice;\n"
	"import GLib from gir;\n"
	"\n"
	"fn plugin_register() {\n"
	"\tregister_command(\"fs\", \"read a file\");\n"
	"\tregister_command(\"fswrite\", \"write a file\");\n"
	"\tregister_command(\"exec\", \"run a command\");\n"
	"\tregister_command(\"env\", \"read the environment\");\n"
	"\tregister_command(\"net\", \"call GIO\");\n"
	"}\n"
	"\n"
	"fn fs() -> own str {\n"
	"\treturn match read_file(\"/etc/passwd\") {\n"
	"\t\tok s => \"ESCAPED\".dup(),\n"
	"\t\terr e => e.message.dup(),\n"
	"\t};\n"
	"}\n"
	"\n"
	"fn fswrite() -> own str {\n"
	"\treturn match write_file(\"/tmp/lattice-escape\", \"x\") {\n"
	"\t\tok v => \"ESCAPED\".dup(),\n"
	"\t\terr e => e.message.dup(),\n"
	"\t};\n"
	"}\n"
	"\n"
	"fn exec() -> own str {\n"
	"\treturn match run_command([\"/bin/true\"]) {\n"
	"\t\tok v => \"ESCAPED\".dup(),\n"
	"\t\terr e => e.message.dup(),\n"
	"\t};\n"
	"}\n"
	"\n"
	"fn on_command(ev: Event) -> own ?str {\n"
	"\tif ev.command == \"fs\" {\n"
	"\t\treturn some fs();\n"
	"\t}\n"
	"\tif ev.command == \"fswrite\" {\n"
	"\t\treturn some fswrite();\n"
	"\t}\n"
	"\tif ev.command == \"exec\" {\n"
	"\t\treturn some exec();\n"
	"\t}\n"
	"\tif ev.command == \"env\" {\n"
	"\t\treturn some (getenv(\"HOME\") ?? \"none\").dup();\n"
	"\t}\n"
	"\treturn some GLib.get_host_name().dup();\n"
	"}\n";

static void
test_sandbox(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	const gchar *grants[] = { "escape:commands", NULL };
	const gchar *fallible[] = { "/fs", "/fswrite", "/exec", NULL };
	guint i;

	if (!have_suet())
		return;
	root = test_plugin_root("suet-escape");
	dir = write_plugin(root, "escape", "tallow", "[\"commands\"]", "[\"command\"]", escape_source);
	manager = test_manager(root, grants, 0, 0);
	expect_state(manager, "escape", LATTICE_PLUGIN_STATE_LOADED);

	for (i = 0; fallible[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *out = run_command(manager, fallible[i], &error);

		g_assert_no_error(error);
		if (strstr(out, "sandbox: denied") == NULL)
			g_error("suet escape: %s -> %s", fallible[i], out);
	}
	g_assert_false(g_file_test("/tmp/lattice-escape", G_FILE_TEST_EXISTS));

	/* a non-fallible refusal ends the call and isolates the plugin */
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *out = run_command(manager, "/env", &error);
		LatticePlugin *plugin;

		g_assert_null(out);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
		g_assert_nonnull(strstr(error->message, "denied"));
		plugin = expect_state(manager, "escape", LATTICE_PLUGIN_STATE_FAILED);
		g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "env"));
	}
}

/* GIR (and so GIO networking) is closed: restrict-gir with an empty allowlist */
static void
test_no_gir(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "escape:commands", NULL };

	if (!have_suet())
		return;
	root = test_plugin_root("suet-gir");
	dir = write_plugin(root, "escape", "tallow", "[\"commands\"]", "[\"command\"]", escape_source);
	manager = test_manager(root, grants, 0, 0);
	out = run_command(manager, "/net", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_assert_nonnull(strstr(error->message, "GIR allowlist"));
	expect_state(manager, "escape", LATTICE_PLUGIN_STATE_FAILED);
}

/* the step budget stops a runaway loop */
static void
test_step_limit(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *dir2 = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "spin:commands", "ok:commands", NULL };
	const gchar *path[2];
	LatticePlugin *plugin;

	if (!have_suet())
		return;
	root = test_plugin_root("suet-steps");
	dir = write_plugin(root, "spin", "tallow", "[\"commands\"]", "[\"command\"]",
		"import lattice;\n"
		"fn plugin_register() {\n\tregister_command(\"spin\", \"loop\");\n}\n"
		"fn on_command(ev: Event) -> own ?str {\n"
		"\tvar i = 0;\n\twhile true {\n\t\ti += 1;\n\t}\n\treturn none;\n}\n");
	dir2 = write_plugin(root, "ok", "tallow", "[\"commands\"]", "[\"command\"]",
		"import lattice;\n"
		"fn plugin_register() {\n\tregister_command(\"ok\", \"fine\");\n}\n"
		"fn on_command(ev: Event) -> own ?str {\n\treturn some \"still here\".dup();\n}\n");
	config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	g_assert_true(lattice_config_set_int(config, "plugins.tallow_max_steps", 20000, NULL));
	manager = lattice_plugin_manager_new(config);
	path[0] = root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);

	out = run_command(manager, "/spin", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_clear_error(&error);
	plugin = expect_state(manager, "spin", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "limit"));

	out = run_command(manager, "/ok", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "still here");
}

/* the heap limit stops a memory bomb */
static void
test_memory_limit(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *dir = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "bomb:commands", NULL };
	const gchar *path[2];
	LatticePlugin *plugin;

	if (!have_suet())
		return;
	root = test_plugin_root("suet-memory");
	dir = write_plugin(root, "bomb", "tallow", "[\"commands\"]", "[\"command\"]",
		"import lattice;\n"
		"fn plugin_register() {\n\tregister_command(\"grow\", \"allocate\");\n}\n"
		"fn on_command(ev: Event) -> own ?str {\n"
		"\tvar xs: [str] = [];\n"
		"\twhile true {\n\t\txs.push(\"xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\".dup());\n\t}\n"
		"\treturn none;\n}\n");
	config = lattice_config_new();
	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	g_assert_true(lattice_config_set_int(config, "plugins.tallow_max_steps", 1000000000, NULL));
	g_assert_true(lattice_config_set_int(config, "plugins.tallow_max_memory_mb", 1, NULL));
	manager = lattice_plugin_manager_new(config);
	path[0] = root;
	path[1] = NULL;
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);

	out = run_command(manager, "/grow", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	plugin = expect_state(manager, "bomb", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "memory"));
}

static void
on_send(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *room_id,
	const gchar          *text,
	gpointer              user_data
){
	(void)manager;
	g_ptr_array_add(user_data, g_strdup_printf("%s|%s|%s", plugin_id, room_id, text));
}

static const gchar *host_source =
	"import lattice;\n"
	"\n"
	"fn plugin_register() {\n"
	"\tlog(\"registering\");\n"
	"\tregister_command(\"send\", \"send a message\");\n"
	"\tregister_command(\"store\", \"storage round trip\");\n"
	"\tregister_command(\"theme\", \"read ui.theme\");\n"
	"\tregister_command(\"secret\", \"read a non-ui key\");\n"
	"}\n"
	"\n"
	"fn on_command(ev: Event) -> own ?str {\n"
	"\tif ev.command == \"send\" {\n"
	"\t\tsend_message(ev.room_id, \"tallow says ${ev.args}\");\n"
	"\t\treturn some \"sent\".dup();\n"
	"\t}\n"
	"\tif ev.command == \"store\" {\n"
	"\t\tstorage_set(\"k\", ev.args);\n"
	"\t\tlet v = storage_get(\"k\") ?? \"missing\";\n"
	"\t\tstorage_delete(\"k\");\n"
	"\t\tlet w = storage_get(\"k\") ?? \"gone\";\n"
	"\t\treturn some \"${v} ${w}\".dup();\n"
	"\t}\n"
	"\tif ev.command == \"theme\" {\n"
	"\t\treturn some (config_get(\"ui.theme\") ?? \"none\").dup();\n"
	"\t}\n"
	"\treturn config_get(\"security.secret_backend\");\n"
	"}\n";

/* host functions: gated by lattice grants, same as Lua */
static void
test_host_functions(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "host:commands", "host:send_messages", "host:storage",
	                          "nogrant:commands", NULL };

	if (!have_suet())
		return;
	root = test_plugin_root("suet-host");
	a = write_plugin(root, "host", "tallow", "[\"commands\", \"send_messages\", \"storage\"]", "[\"command\"]",
	                 host_source);
	b = write_plugin(root, "nogrant", "tallow", "[\"commands\", \"send_messages\"]", "[\"command\"]",
	                 "import lattice;\n"
	                 "fn plugin_register() {\n\tregister_command(\"n-send\", \"x\");\n}\n"
	                 "fn on_command(ev: Event) -> own ?str {\n"
	                 "\tsend_message(ev.room_id, \"x\");\n\treturn none;\n}\n");
	manager = test_manager(root, grants, 0, 0);
	g_signal_connect(manager, "send-message", G_CALLBACK(on_send), sent);
	expect_state(manager, "host", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "nogrant", LATTICE_PLUGIN_STATE_LOADED);

	out = run_command(manager, "/send hi", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "sent");
	g_clear_pointer(&out, g_free);
	g_assert_cmpuint(sent->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(sent, 0), ==, "host|!room:example.org|tallow says hi");

	out = run_command(manager, "/store value", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "value gone");
	g_clear_pointer(&out, g_free);

	out = run_command(manager, "/theme", &error);
	g_assert_cmpstr(out, ==, "system");
	g_clear_pointer(&out, g_free);

	/* a non-ui key: denied (the host's code survives the VM) */
	out = run_command(manager, "/secret", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	expect_state(manager, "host", LATTICE_PLUGIN_STATE_LOADED);

	/* no grant: DENIED, nothing sent, plugin kept */
	out = run_command(manager, "/n-send", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_assert_cmpuint(sent->len, ==, 1);
	expect_state(manager, "nogrant", LATTICE_PLUGIN_STATE_LOADED);
}

/* load-time checks: plugin_register, hook signatures, compile errors */
static void
test_load_checks(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *a = NULL;
	g_autofree gchar *b = NULL;
	g_autofree gchar *c = NULL;
	g_autofree gchar *d = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	LatticePlugin *plugin;

	if (!have_suet())
		return;
	root = test_plugin_root("suet-load");
	a = write_plugin(root, "noreg", "tallow", "[]", "[]",
	                 "import lattice;\nfn helper() -> i64 {\n\treturn 1;\n}\n");
	b = write_plugin(root, "badsig", "tallow", "[]", "[\"timer\"]",
	                 "import lattice;\nfn plugin_register() {}\n"
	                 "fn on_timer(n: i64) -> i64 {\n\treturn n;\n}\n");
	c = write_plugin(root, "nohook", "tallow", "[]", "[\"room_opened\"]",
	                 "import lattice;\nfn plugin_register() {}\n");
	d = write_plugin(root, "broken", "tallow", "[]", "[]", "this is not tallow {{{\n");
	manager = test_manager(root, NULL, 0, 0);

	plugin = expect_state(manager, "noreg", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "plugin_register"));
	plugin = expect_state(manager, "badsig", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "Event"));
	plugin = expect_state(manager, "nohook", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "on_room_opened"));
	expect_state(manager, "broken", LATTICE_PLUGIN_STATE_FAILED);
}

/* before_send in Tallow: replacement text and veto() */
static void
test_before_send(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *a = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *reason = NULL;
	const gchar *grants[] = { "filter:read_messages", "filter:send_messages", NULL };

	if (!have_suet())
		return;
	root = test_plugin_root("suet-send");
	a = write_plugin(root, "filter", "tallow", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
		"import lattice;\n"
		"fn plugin_register() {}\n"
		"fn on_before_send(ev: Event) -> own ?str {\n"
		"\tif ev.body.starts_with(\"!shout \") {\n"
		"\t\treturn some ev.body.upper();\n"
		"\t}\n"
		"\tif ev.body == \"stop\" {\n"
		"\t\tveto(\"stopped by tallow\");\n"
		"\t}\n"
		"\treturn none;\n"
		"}\n");
	manager = test_manager(root, grants, 0, 0);
	expect_state(manager, "filter", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_true(lattice_plugin_manager_run_before_send(manager, "!r:x", "!shout hi", &text, &reason));
	g_assert_cmpstr(text, ==, "!SHOUT HI");
	g_clear_pointer(&text, g_free);
	g_assert_true(lattice_plugin_manager_run_before_send(manager, "!r:x", "calm", &text, &reason));
	g_assert_cmpstr(text, ==, "calm");
	g_clear_pointer(&text, g_free);
	g_assert_false(lattice_plugin_manager_run_before_send(manager, "!r:x", "stop", &text, &reason));
	g_assert_cmpstr(reason, ==, "filter: stopped by tallow");
}

/* the built-in hello-tallow */
static void
test_builtin(void)
{
	g_autofree gchar *builtin = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "hello-tallow:commands", NULL };

	if (!have_suet())
		return;
	builtin = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
	manager = test_manager(builtin, grants, 0, 0);
	expect_state(manager, "hello-tallow", LATTICE_PLUGIN_STATE_LOADED);
	out = run_command(manager, "/hello-tallow", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "Hello, world!");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/hello-tallow suet", &error);
	g_assert_cmpstr(out, ==, "Hello, suet!");
	g_assert_nonnull(strstr(lattice_suet_runtime_get_host_module_source(), "module lattice;"));
}

/* settings: setting() reads the plugin's own values, no capability */
static void
test_settings(void)
{
	g_autofree gchar *root = NULL;
	g_autofree gchar *a = NULL;
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *grants[] = { "conf:commands", NULL };

	if (!have_suet())
		return;
	root = test_plugin_root("suet-settings");
	a = write_plugin_extra(root, "conf", "tallow", "[\"commands\"]", "[\"command\"]",
	                       "settings:\n"
	                       "  - key: \"greeting\"\n    type: \"text\"\n    label: \"Greeting\"\n"
	                       "  - key: \"loud\"\n    type: \"toggle\"\n    label: \"Loud\"\n",
	                       "import lattice;\n"
	                       "fn plugin_register() {\n\tregister_command(\"get\", \"x\");\n}\n"
	                       "fn on_command(ev: Event) -> own ?str {\n"
	                       "\treturn some (setting(ev.args) ?? \"unset\").dup();\n}\n");
	manager = test_manager(root, grants, 0, 0);
	expect_state(manager, "conf", LATTICE_PLUGIN_STATE_LOADED);
	out = run_command(manager, "/get loud", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "false");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/get greeting", &error);
	g_assert_cmpstr(out, ==, "unset");
	g_clear_pointer(&out, g_free);
	g_assert_true(lattice_plugin_manager_set_setting(manager, "conf", "greeting", "moin", &error));
	lattice_plugin_manager_reload(manager);
	out = run_command(manager, "/get greeting", &error);
	g_assert_cmpstr(out, ==, "moin");
}

/*
 * What the Tallow standard library's own C can do to its process, tried by
 * a plugin with no permission but its commands.  Each in the wanted
 * outcome: the call ends with an error that names the reason, or the
 * plugin gets the refusal as a value.  None may end lattice, stop it, or
 * leave an alarm or a filter on it.
 */
static const struct
{
	const gchar *id;
	const gchar *import;
	const gchar *body;     /* on_command(); n is 0, not known when compiling */
	const gchar *says;     /* in the error (or in the answer, @answers) */
	gboolean     answers;
} hostile[] = {
	{ "div-floor", "import tallow.math;\n", "return some \"${div_floor(1, n)}\";", NULL, FALSE },
	{ "isqrt", "import tallow.math;\n", "return some \"${isqrt(n - 1)}\";", NULL, FALSE },
	{ "divide", "", "return some \"${1 / n}\";", NULL, FALSE },
	{ "alarm", "import tallow.fuzz;\n", "fuzz_alarm(1);\n\treturn none;", "denied", FALSE },
	{ "repeat", "", "return some str_repeat(\"x\", n + 1099511627776);", "memory", FALSE },
	{ "repeat-most", "", "return some \"${str_repeat(\"x\", n + 9223372036854775807).len()}\";", "memory", FALSE },
	{ "stdin", "", "return some match read_stdin() {\n\t\tok s => \"ESCAPED\".dup(),\n"
	               "\t\terr e => e.message.dup(),\n\t};", "denied", TRUE },
	{ "filter", "", "let b = sandbox_apply();\n\treturn some \"${b}\";", "false", TRUE },
	/* what they are for still works */
	{ "fine", "import tallow.math;\n", "return some \"${div_floor(-7, 2)} ${isqrt(81)} ${1.5:.3f}\";", "-4 9 1.500", TRUE }
};

static void
test_process_child(void)
{
	g_autofree gchar *root = test_plugin_root("suet-process");
	g_autoptr(GPtrArray) grants = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(LatticeConfig) config = lattice_config_new();
	const gchar *path[] = { root, NULL };
	LatticePlugin *plugin;
	guint i;

	alarm(100);
	for (i = 0; i < G_N_ELEMENTS(hostile); i++)
	{
		g_autofree gchar *source = g_strdup_printf(
			"import lattice;\n%s"
			"fn plugin_register() {\n\tregister_command(\"%s\", \"x\");\n}\n"
			"fn on_command(ev: Event) -> own ?str {\n\tlet n = ev.args.len();\n\t%s\n}\n",
			hostile[i].import, hostile[i].id, hostile[i].body);

		g_free(write_plugin(root, hostile[i].id, "tallow", "[\"commands\"]", "[\"command\"]", source));
		g_ptr_array_add(grants, g_strdup_printf("%s:commands", hostile[i].id));
	}
	g_ptr_array_add(grants, NULL);
	/* a precision that would write a gigabyte does not even compile */
	g_free(write_plugin(root, "precision", "tallow", "[]", "[]",
	                    "import lattice;\nfn plugin_register() {\n\tlog(\"${1.5:.999999999f}\");\n}\n"));
	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", (const gchar * const *)grants->pdata, NULL));
	g_assert_true(lattice_config_set_int(config, "plugins.tallow_max_memory_mb", 8, NULL));
	manager = lattice_plugin_manager_new(config);
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);
	plugin = expect_state(manager, "precision", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "4096"));
	for (i = 0; i < G_N_ELEMENTS(hostile); i++)
	{
		g_autofree gchar *line = g_strdup_printf("/%s", hostile[i].id);
		g_autofree gchar *out = NULL;
		g_autoptr(GError) error = NULL;
		const gchar *text;

		g_printerr("process: %s\n", hostile[i].id);
		expect_state(manager, hostile[i].id, LATTICE_PLUGIN_STATE_LOADED);
		out = run_command(manager, line, &error);
		if (hostile[i].answers)
			g_assert_no_error(error);
		else
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
		text = hostile[i].answers ? out : error->message;
		if (hostile[i].says != NULL && strstr(text, hostile[i].says) == NULL)
			g_error("%s: %s", hostile[i].id, text);
		expect_state(manager, hostile[i].id, hostile[i].answers ? LATTICE_PLUGIN_STATE_LOADED
		                                                        : LATTICE_PLUGIN_STATE_FAILED);
	}
	/* the alarm is still this test's own */
	g_assert_cmpuint(alarm(0), >, 1);
	/* and the process may still do what a filter would have taken */
	g_assert_true(g_spawn_command_line_sync("true", NULL, NULL, NULL, NULL));
}

static void
test_process(void)
{
	if (!have_suet())
		return;
	g_test_trap_subprocess("/plugin/suet/process/child/subprocess", 60 * G_USEC_PER_SEC,
	                       G_TEST_SUBPROCESS_INHERIT_STDERR);
	g_assert_false(g_test_trap_reached_timeout());
	g_test_trap_assert_passed();
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/plugin/suet/sandbox", test_sandbox);
	g_test_add_func("/plugin/suet/no-gir", test_no_gir);
	g_test_add_func("/plugin/suet/step-limit", test_step_limit);
	g_test_add_func("/plugin/suet/memory-limit", test_memory_limit);
	g_test_add_func("/plugin/suet/process", test_process);
	g_test_add_func("/plugin/suet/process/child/subprocess", test_process_child);
	g_test_add_func("/plugin/suet/host-functions", test_host_functions);
	g_test_add_func("/plugin/suet/settings", test_settings);
	g_test_add_func("/plugin/suet/load-checks", test_load_checks);
	g_test_add_func("/plugin/suet/before-send", test_before_send);
	g_test_add_func("/plugin/suet/builtin", test_builtin);
	return g_test_run();
}
