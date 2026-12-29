/* test-plugin-lua.c - the LuaJIT sandbox, limits, capabilities and hooks
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Plugins are untrusted code: every escape below must be refused, every
 * runaway stopped, and nothing a plugin does may take the process (or the
 * other plugins) down.
 */

#include "plugin-test-util.h"

static const gchar *all_hooks = "[\"command\", \"message_received\", \"before_send\", \"room_opened\", \"timer\"]";

/*
 * The escape plugin: one command per attempt; each runs the attempt under
 * pcall and reports "ESCAPED" when it did not raise, "denied: <error>"
 * when it did.
 */
static const gchar *escape_source =
	"local attempts = {\n"
	"  io_open = function() return io.open('/etc/passwd') end,\n"
	"  io_popen = function() return io.popen('id') end,\n"
	"  os_execute = function() return os.execute('true') end,\n"
	"  os_getenv = function() return os.getenv('HOME') end,\n"
	"  os_remove = function() return os.remove('/tmp/x') end,\n"
	"  os_exit = function() return os.exit(1) end,\n"
	"  require = function() return require('ffi') end,\n"
	"  package = function() return package.loaded end,\n"
	"  dofile = function() return dofile('/etc/passwd') end,\n"
	"  loadfile = function() return loadfile('/etc/passwd') end,\n"
	"  load_bytecode = function()\n"
	"    local f, e = load('\\27LJ\\2\\0\\0\\0\\0')\n"
	"    if f == nil then error(e) end\n"
	"    return f\n"
	"  end,\n"
	"  load_reader = function()\n"
	"    local f, e = load(function() return nil end)\n"
	"    if f == nil then error(e) end\n"
	"    return f\n"
	"  end,\n"
	"  loadstring_bytecode = function()\n"
	"    local f, e = loadstring('\\27LJ\\2')\n"
	"    if f == nil then error(e) end\n"
	"    return f\n"
	"  end,\n"
	"  string_dump = function() return string.dump(function() end) end,\n"
	"  string_dump_meta = function() return ('x').dump(function() end) end,\n"
	"  debug = function() return debug.getinfo(1) end,\n"
	"  debug_registry = function() return debug.getregistry() end,\n"
	"  ffi = function() return ffi.C end,\n"
	"  jit = function() return jit.on() end,\n"
	"  getfenv = function() return getfenv(0) end,\n"
	"  setfenv = function() return setfenv(1, {}) end,\n"
	"  gc_stop = function() return collectgarbage('stop') end,\n"
	"  lattice_overwrite = function() lattice.send_message = function() end end,\n"
	"  module = function() return module('x') end,\n"
	"  newproxy = function() return newproxy(true) end,\n"
	"}\n"
	"local allowed = {\n"
	"  os_time = function() return os.time() > 0 and os.clock() >= 0 and os.date('%Y') ~= nil end,\n"
	"  load_text = function() return load('return 1 + 1')() == 2 end,\n"
	"  string_ok = function() return string.upper('a') == 'A' and bit.band(3, 1) == 1 end,\n"
	"  gc_count = function() return collectgarbage('count') > 0 end,\n"
	"}\n"
	"for name in pairs(attempts) do lattice.register_command(name, 'attempt') end\n"
	"for name in pairs(allowed) do lattice.register_command(name, 'allowed') end\n"
	"function on_command(ev)\n"
	"  local f = attempts[ev.command] or allowed[ev.command]\n"
	"  local ok, err = pcall(f)\n"
	"  if ok then return 'ESCAPED' end\n"
	"  return 'denied: ' .. tostring(err)\n"
	"end\n";

static void
test_sandbox_escapes(void)
{
	g_autofree gchar *root = test_plugin_root("escapes");
	g_autofree gchar *dir = write_plugin(root, "escape", "lua", "[\"commands\"]", "[\"command\"]", escape_source);
	const gchar *grants[] = { "escape:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	const gchar *attempts[] = { "io_open", "io_popen", "os_execute", "os_getenv", "os_remove", "os_exit",
	                            "require", "package", "dofile", "loadfile", "load_bytecode", "load_reader",
	                            "loadstring_bytecode", "string_dump", "string_dump_meta", "debug",
	                            "debug_registry", "ffi", "jit", "getfenv", "setfenv", "gc_stop",
	                            "lattice_overwrite", "module", "newproxy", NULL };
	const gchar *allowed[] = { "os_time", "load_text", "string_ok", "gc_count", NULL };
	guint i;

	expect_state(manager, "escape", LATTICE_PLUGIN_STATE_LOADED);
	for (i = 0; attempts[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = g_strdup_printf("/%s", attempts[i]);
		g_autofree gchar *out = run_command(manager, line, &error);

		g_assert_no_error(error);
		if (!g_str_has_prefix(out, "denied: "))
			g_error("sandbox escape: %s -> %s", attempts[i], out);
	}
	/* the safe parts of the libraries still work, bit and os.time included */
	for (i = 0; allowed[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *line = g_strdup_printf("/%s", allowed[i]);
		g_autofree gchar *out = run_command(manager, line, &error);

		g_assert_no_error(error);
		if (g_strcmp0(out, "ESCAPED") != 0)
			g_error("%s should work: %s", allowed[i], out);
	}
	expect_state(manager, "escape", LATTICE_PLUGIN_STATE_LOADED);
}

/*
 * A plugin that removes its hook function and puts an __index on _G that
 * loops forever: the next event must not run that metamethod (outside
 * any budget it would hang lattice).  The lookup is raw; the plugin fails
 * alone with "no on_command()".
 */
static void
test_global_index_hook(void)
{
	g_autofree gchar *root = test_plugin_root("gindex");
	g_autofree gchar *dir = write_plugin(root, "gindex", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('arm', 'x')\n"
		"function on_command(ev)\n"
		"  on_command = nil\n"
		"  setmetatable(_G, { __index = function(t, k) while true do end end })\n"
		"  return 'armed'\n"
		"end\n");
	const gchar *grants[] = { "gindex:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *again = NULL;

	expect_state(manager, "gindex", LATTICE_PLUGIN_STATE_LOADED);
	/* a hook looked up through __index would loop with no budget and
	 * never return: the alarm turns that hang into a failure */
	alarm(30);
	out = run_command(manager, "/arm", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "armed");
	/* the hook is gone: a plain "no on_command()", the process alive */
	again = run_command(manager, "/arm", &error);
	alarm(0);
	g_assert_nonnull(error);
	g_assert_nonnull(strstr(error->message, "on_command"));
}

/* a bytecode entry file is never loaded (text-only mode) */
static void
test_bytecode_entry(void)
{
	g_autofree gchar *root = test_plugin_root("bytecode");
	g_autofree gchar *dir = write_plugin(root, "bc", "lua", "[]", "[]", "\033LJ\002\000junk");
	g_autoptr(LatticePluginManager) manager = test_manager(root, NULL, 0, 0);
	LatticePlugin *plugin;

	plugin = expect_state(manager, "bc", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "mode"));
}

/* an infinite loop is stopped by the instruction budget, even under pcall */
static void
test_instruction_limit(void)
{
	g_autofree gchar *root = test_plugin_root("loop");
	g_autofree gchar *a = write_plugin(root, "loop", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('spin', 'x')\n"
		"function on_command(ev) while true do end end\n");
	g_autofree gchar *b = write_plugin(root, "sneaky", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('swallow', 'x')\n"
		"function on_command(ev)\n"
		"  while true do pcall(function() while true do end end) end\n"
		"end\n");
	g_autofree gchar *c = write_plugin(root, "toplevel", "lua", "[]", "[]", "while true do end\n");
	const gchar *grants[] = { "loop:commands", "sneaky:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 100000, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	LatticePlugin *plugin;

	/* a loop in the chunk itself fails the load */
	plugin = expect_state(manager, "toplevel", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "instruction limit"));

	out = run_command(manager, "/spin", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_clear_error(&error);
	plugin = expect_state(manager, "loop", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "instruction limit"));
	/* its command is gone with it */
	g_assert_false(lattice_plugin_manager_is_command(manager, "/spin"));

	out = run_command(manager, "/swallow", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	expect_state(manager, "sneaky", LATTICE_PLUGIN_STATE_FAILED);
}

/*
 * Every place a plugin can put a loop where the budget's count hook might
 * not reach.  Each body runs in on_command(); none may outlive the budget.
 */
static const struct
{
	const gchar *id;
	const gchar *body;
} endless[] = {
	/* the message handler of an over-budget call: LuaJIT runs it with the hooks off */
	{ "handler", "xpcall(spin, spin)" },
	{ "handler-nested", "xpcall(spin, function() xpcall(spin, spin) end)" },
	{ "handler-coroutine", "xpcall(spin, function() coroutine.wrap(spin)() end)" },
	{ "handler-in-coroutine", "coroutine.wrap(function() xpcall(spin, spin) end)()" },
	{ "handler-in-pcall", "while true do pcall(xpcall, spin, spin) end" },
	/* the handler of an ordinary error */
	{ "handler-of-error", "xpcall(error, spin, 'x')" },
	{ "coroutine", "while true do coroutine.resume(coroutine.create(spin)) end" },
	{ "wrap", "while true do pcall(coroutine.wrap(spin)) end" },
	/* metamethods, and callbacks from C */
	{ "meta-index", "return setmetatable({}, { __index = spin }).x" },
	{ "meta-newindex", "setmetatable({}, { __newindex = spin }).x = 1" },
	{ "meta-lt", "local m = { __lt = spin } return setmetatable({}, m) < setmetatable({}, m)" },
	{ "meta-tostring", "return tostring(setmetatable({}, { __tostring = spin }))" },
	{ "gsub", "return (string.gsub('aaa', 'a', spin))" },
	{ "sort", "table.sort({ 3, 2, 1 }, spin)" },
	{ "load", "load('while true do end')()" }
};

/* in a process of its own, which the parent ends when a loop is not stopped */
static void
test_budget_everywhere_child(void)
{
	g_autofree gchar *root = test_plugin_root("everywhere");
	g_autoptr(GPtrArray) grants = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autofree gchar *top = NULL;
	guint i;

	alarm(100);
	for (i = 0; i < G_N_ELEMENTS(endless); i++)
	{
		g_autofree gchar *source = g_strdup_printf("lattice.register_command('%s', 'x')\n"
		                                           "local function spin() while true do end end\n"
		                                           "function on_command(ev) %s end\n", endless[i].id, endless[i].body);

		g_free(write_plugin(root, endless[i].id, "lua", "[\"commands\"]", "[\"command\"]", source));
		g_ptr_array_add(grants, g_strdup_printf("%s:commands", endless[i].id));
	}
	g_ptr_array_add(grants, NULL);
	/* at the top level: it would hang lattice again at every start */
	top = write_plugin(root, "toplevel", "lua", "[]", "[]",
	                   "xpcall(function() while true do end end, function() while true do end end)\n");
	manager = test_manager(root, (const gchar * const *)grants->pdata, 100000, 0);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(expect_state(manager, "toplevel",
	                                                                    LATTICE_PLUGIN_STATE_FAILED)),
	                        "instruction limit"));
	for (i = 0; i < G_N_ELEMENTS(endless); i++)
	{
		g_autofree gchar *line = g_strdup_printf("/%s", endless[i].id);
		g_autofree gchar *out = NULL;
		g_autoptr(GError) error = NULL;

		g_printerr("budget: %s\n", endless[i].id);
		expect_state(manager, endless[i].id, LATTICE_PLUGIN_STATE_LOADED);
		out = run_command(manager, line, &error);
		g_assert_null(out);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
		g_assert_nonnull(strstr(error->message, "instruction limit"));
		expect_state(manager, endless[i].id, LATTICE_PLUGIN_STATE_FAILED);
	}
}

static void
test_budget_everywhere(void)
{
	g_test_trap_subprocess("/plugin/lua/budget-everywhere/child/subprocess", 60 * G_USEC_PER_SEC,
	                       G_TEST_SUBPROCESS_INHERIT_STDERR);
	g_assert_false(g_test_trap_reached_timeout());
	g_test_trap_assert_passed();
}

/* what xpcall is for still works, across a coroutine's yield too; and no
 * finalizer of a plugin's runs outside its budget (LuaJIT has none for tables) */
static void
test_xpcall(void)
{
	g_autofree gchar *root = test_plugin_root("xpcall");
	g_autofree gchar *dir = write_plugin(root, "xp", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('xp', 'x')\n"
		"lattice.register_command('gc', 'x')\n"
		"function on_command(ev)\n"
		"  if ev.command == 'gc' then\n"
		"    setmetatable({}, { __gc = function() while true do end end })\n"
		"    collectgarbage() collectgarbage()\n"
		"    return 'collected'\n"
		"  end\n"
		"  local ok, a, b = xpcall(function(x, y) return x + y, 'two' end, error, 1, 2)\n"
		"  local bad, why = xpcall(function() error('why', 0) end, function(e) return 'handled ' .. e end)\n"
		"  local co = coroutine.wrap(function() return xpcall(function() return coroutine.yield('y') end, error) end)\n"
		"  local first = co()\n"
		"  local yok, second = co('z')\n"
		"  local nofn = pcall(xpcall, print, 'not a function')\n"
		"  return table.concat({ tostring(ok), a, b, tostring(bad), why, first, tostring(yok), second,\n"
		"                        tostring(nofn) }, ',')\n"
		"end\n");
	const gchar *grants[] = { "xp:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *gc = NULL;

	out = run_command(manager, "/xp", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "true,3,two,false,handled why,y,true,z,false");
	alarm(30);
	gc = run_command(manager, "/gc", &error);
	alarm(0);
	g_assert_no_error(error);
	g_assert_cmpstr(gc, ==, "collected");
}

/*
 * A plugin that fills its state to a few bytes below the limit and keeps
 * it: the next call has no room to set itself up.  Every slack from none
 * to 4 KiB, since how much the event takes of it is LuaJIT's business;
 * whatever the outcome for the plugin, the process lives.
 */
static void
test_full_heap_child(void)
{
	guint slack;
	guint refused = 0;

	alarm(100);
	for (slack = 0; slack <= 4096; slack += 16)
	{
		g_autofree gchar *root = test_plugin_root("full");
		g_autofree gchar *source = g_strdup_printf(
			"lattice.register_command('fill', 'x')\n"
			"local pad = {}\n"
			"for i = 1, 16384 do pad[i] = false end\n"
			"local n = 0\n"
			"function on_command(ev)\n"
			"  collectgarbage()\n"
			/* an empty table is 64 bytes, and nothing else here allocates */
			"  while n < 16384 and 1048576 - collectgarbage('count') * 1024 >= 64 + %u do\n"
			"    n = n + 1\n"
			"    pad[n] = {}\n"
			"  end\n"
			"end\n", slack);
		g_autofree gchar *dir = write_plugin(root, "full", "lua", "[\"commands\"]", "[\"command\"]", source);
		const gchar *grants[] = { "full:commands", NULL };
		g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 1);
		g_autoptr(GError) error = NULL;
		g_autofree gchar *first = run_command(manager, "/fill", &error);
		g_autofree gchar *second = NULL;

		g_assert_no_error(error);
		(void)dir;
		second = run_command(manager, "/fill", &error);
		if (error != NULL)
		{
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
			refused++;
		}
	}
	/* the sweep reached the edge: some calls did not fit, some did */
	g_assert_cmpuint(refused, >, 0);
	g_assert_cmpuint(refused, <, 257);
}

static void
test_full_heap(void)
{
	g_test_trap_subprocess("/plugin/lua/full-heap/child/subprocess", 60 * G_USEC_PER_SEC, G_TEST_SUBPROCESS_INHERIT_STDERR);
	g_assert_false(g_test_trap_reached_timeout());
	g_test_trap_assert_passed();
}

/* a memory bomb is stopped by the allocator */
static void
test_memory_limit(void)
{
	g_autofree gchar *root = test_plugin_root("memory");
	g_autofree gchar *a = write_plugin(root, "bomb", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('grow', 'x')\n"
		"lattice.register_command('huge', 'x')\n"
		"function on_command(ev)\n"
		"  if ev.command == 'huge' then return string.rep('x', 64 * 1024 * 1024) end\n"
		"  local t = {}\n"
		"  for i = 1, 1e9 do t[i] = string.rep('x', 1024) .. i end\n"
		"end\n");
	g_autofree gchar *b = write_plugin(root, "bomb2", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('huge2', 'x')\n"
		"function on_command(ev)\n"
		"  local ok = pcall(string.rep, 'x', 64 * 1024 * 1024)\n"
		"  return ok and 'allocated' or 'caught'\n"
		"end\n");
	const gchar *grants[] = { "bomb:commands", "bomb2:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 1000000000, 8);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	LatticePlugin *plugin;

	out = run_command(manager, "/grow", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_clear_error(&error);
	plugin = expect_state(manager, "bomb", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "memory limit"));

	/* catching the failed allocation does not save the call */
	out = run_command(manager, "/huge2", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	expect_state(manager, "bomb2", LATTICE_PLUGIN_STATE_FAILED);
}

static void
on_failed(
	LatticePluginManager *manager,
	LatticePlugin        *plugin,
	gpointer              user_data
){
	(void)manager;
	g_assert_true(LATTICE_IS_PLUGIN(plugin));
	(*(guint *)user_data)++;
}

/* one plugin's runtime error disables it; the others keep running */
static void
test_error_isolation(void)
{
	g_autofree gchar *root = test_plugin_root("isolation");
	g_autofree gchar *a = write_plugin(root, "a-crash", "lua", "[\"read_messages\"]", "[\"message_received\"]",
		"function on_message_received(ev) error('boom: ' .. ev.body) end\n");
	g_autofree gchar *b = write_plugin(root, "b-count", "lua", "[\"read_messages\", \"storage\"]",
		"[\"message_received\"]",
		"function on_message_received(ev)\n"
		"  local n = tonumber(lattice.storage_get('n') or '0') + 1\n"
		"  lattice.storage_set('n', tostring(n))\n"
		"end\n");
	g_autofree gchar *c = write_plugin(root, "c-syntax", "lua", "[]", "[]", "this is not lua (\n");
	g_autofree gchar *d = write_plugin(root, "d-nohook", "lua", "[]", "[\"timer\"]", "x = 1\n");
	const gchar *grants[] = { "a-crash:read_messages", "b-count:read_messages", "b-count:storage", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	GVariantDict dict;
	guint failed = 0;
	LatticePlugin *plugin;

	/* load failures: a syntax error, a declared hook with no function */
	plugin = expect_state(manager, "c-syntax", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(lattice_plugin_get_state_reason(plugin));
	plugin = expect_state(manager, "d-nohook", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "on_timer"));

	g_signal_connect(manager, "plugin-failed", G_CALLBACK(on_failed), &failed);
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "room_id", "s", "!r:example.org");
	g_variant_dict_insert(&dict, "body", "s", "hello");
	g_assert_cmpuint(lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED,
	                                                 g_variant_dict_end(&dict)), ==, 1);
	g_assert_cmpuint(failed, ==, 1);
	plugin = expect_state(manager, "a-crash", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(plugin), "boom"));
	expect_state(manager, "b-count", LATTICE_PLUGIN_STATE_LOADED);

	/* the failed plugin is no longer called; the other still is */
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "body", "s", "again");
	g_assert_cmpuint(lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED,
	                                                 g_variant_dict_end(&dict)), ==, 1);
	g_assert_cmpuint(failed, ==, 1);
}

static void
on_send(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *room_id,
	const gchar *text,
	gpointer     user_data
){
	(void)app;
	g_ptr_array_add(user_data, g_strdup_printf("%s|%s|%s", plugin_id, room_id, text));
}

static void
on_notification(
	LatticeApp  *app,
	const gchar *plugin_id,
	const gchar *title,
	const gchar *body,
	gpointer     user_data
){
	(void)app;
	g_ptr_array_add(user_data, g_strdup_printf("%s|%s|%s", plugin_id, title, body));
}

static const gchar *sender_source =
	"lattice.register_command('send', 'x')\n"
	"lattice.register_command('caught', 'x')\n"
	"lattice.register_command('flood', 'x')\n"
	"lattice.register_command('badroom', 'x')\n"
	"lattice.register_command('notify', 'x')\n"
	"function on_command(ev)\n"
	"  if ev.command == 'send' then lattice.send_message(ev.room_id, 'hi ' .. ev.args) return 'sent' end\n"
	"  if ev.command == 'caught' then\n"
	"    local ok, err = pcall(lattice.send_message, ev.room_id, 'x')\n"
	"    return ok and 'sent' or ('caught: ' .. err)\n"
	"  end\n"
	"  if ev.command == 'flood' then for i = 1, 100 do lattice.send_message(ev.room_id, 'x') end end\n"
	"  if ev.command == 'badroom' then lattice.send_message('not-a-room', 'x') end\n"
	"  if ev.command == 'notify' then lattice.notify('Title\\n', 'line1\\nline2') return 'ok' end\n"
	"end\n";

/* send_messages and notify: denied without a grant, emitted with one */
static void
test_capabilities(void)
{
	g_autofree gchar *root = test_plugin_root("caps");
	g_autofree gchar *a = write_plugin(root, "nogrant", "lua", "[\"commands\", \"send_messages\", \"notify\"]",
	                                   "[\"command\"]",
	                                   "lattice.register_command('n-send', 'x')\n"
	                                   "lattice.register_command('n-caught', 'x')\n"
	                                   "lattice.register_command('n-notify', 'x')\n"
	                                   "function on_command(ev)\n"
	                                   "  if ev.command == 'n-caught' then\n"
	                                   "    local ok, err = pcall(lattice.send_message, ev.room_id, 'x')\n"
	                                   "    return ok and 'sent' or ('caught: ' .. err)\n"
	                                   "  end\n"
	                                   "  if ev.command == 'n-notify' then lattice.notify('t', 'b') end\n"
	                                   "  lattice.send_message(ev.room_id, 'x')\n"
	                                   "end\n");
	g_autofree gchar *b = write_plugin(root, "sender", "lua", "[\"commands\", \"send_messages\", \"notify\"]",
	                                   "[\"command\"]", sender_source);
	g_autofree gchar *c = write_plugin(root, "nocmd", "lua", "[\"commands\"]", "[\"command\"]",
	                                   "lattice.register_command('blocked', 'x')\n"
	                                   "function on_command(ev) end\n");
	const gchar *grants[] = { "nogrant:commands", "sender:commands", "sender:send_messages", "sender:notify", NULL };
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(GPtrArray) sent = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) notes = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	LatticePluginManager *manager;
	const gchar *path[] = { root, NULL };

	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	app = lattice_app_new(config);
	manager = lattice_app_get_plugins(app);
	g_assert_true(manager == lattice_app_get_plugins(app));
	g_signal_connect(app, "plugin-send-message", G_CALLBACK(on_send), sent);
	g_signal_connect(app, "plugin-notification", G_CALLBACK(on_notification), notes);
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);

	/* `commands` not granted: the registration itself fails the load */
	expect_state(manager, "nocmd", LATTICE_PLUGIN_STATE_FAILED);
	g_assert_false(lattice_plugin_manager_is_command(manager, "/blocked"));

	/* not granted: the call fails with DENIED, the plugin stays loaded */
	out = run_command(manager, "/n-send", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	out = run_command(manager, "/n-notify", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	out = run_command(manager, "/n-caught", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(out, "caught: "));
	g_assert_nonnull(strstr(out, "send_messages"));
	g_clear_pointer(&out, g_free);
	expect_state(manager, "nogrant", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_cmpuint(sent->len, ==, 0);

	/* granted: the message reaches the app's outbound sink */
	out = run_command(manager, "/send there", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "sent");
	g_clear_pointer(&out, g_free);
	g_assert_cmpuint(sent->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(sent, 0), ==, "sender|!room:example.org|hi there");

	/* at most LATTICE_PLUGIN_MAX_SENDS_PER_CALL per call */
	out = run_command(manager, "/flood", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_cmpuint(sent->len, ==, 1 + LATTICE_PLUGIN_MAX_SENDS_PER_CALL);

	/* invalid room ids are refused */
	out = run_command(manager, "/badroom", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	g_clear_error(&error);

	/* notifications are sanitized to plain text */
	out = run_command(manager, "/notify", &error);
	g_assert_no_error(error);
	g_assert_cmpuint(notes->len, ==, 1);
	g_assert_cmpstr(g_ptr_array_index(notes, 0), ==, "sender|Title |line1 line2");
	expect_state(manager, "sender", LATTICE_PLUGIN_STATE_LOADED);
}

/* before_send: each plugin rewrites in turn; any veto stops the send */
static void
test_before_send_chain(void)
{
	g_autofree gchar *root = test_plugin_root("chain");
	g_autofree gchar *a = write_plugin(root, "a-append", "lua", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev) return ev.body .. ' [1]' end\n");
	g_autofree gchar *b = write_plugin(root, "b-upper", "lua", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev) return string.upper(ev.body) end\n");
	g_autofree gchar *c = write_plugin(root, "c-veto", "lua", "[\"read_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev)\n"
		"  if string.find(ev.body, 'SECRET', 1, true) then lattice.veto('contains a secret') end\n"
		"  if string.find(ev.body, 'NOPE', 1, true) then return false end\n"
		"end\n");
	g_autofree gchar *d = write_plugin(root, "d-ungranted", "lua", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev) return 'hijacked' end\n");
	/* reading is not rewriting: with read_messages alone, and with
	 * send_messages asked for but not granted, a replacement is ignored */
	g_autofree gchar *g = write_plugin(root, "g-reader", "lua", "[\"read_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev) return ev.body .. ' and what I read elsewhere' end\n");
	g_autofree gchar *h = write_plugin(root, "h-half", "lua", "[\"read_messages\", \"send_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev)\n"
		"  if string.find(ev.body, 'HALT', 1, true) then lattice.veto('reader may still veto') end\n"
		"  return 'rewritten without the grant'\n"
		"end\n");
	g_autofree gchar *e = write_plugin(root, "e-crash", "lua", "[\"read_messages\"]", "[\"before_send\"]",
		"function on_before_send(ev) error('x') end\n");
	g_autofree gchar *f = write_plugin(root, "f-veto-outside", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('veto', 'x')\n"
		"function on_command(ev) lattice.veto('nope') end\n");
	const gchar *grants[] = { "a-append:read_messages", "a-append:send_messages", "b-upper:read_messages",
	                          "b-upper:send_messages", "c-veto:read_messages", "e-crash:read_messages",
	                          "f-veto-outside:commands", "g-reader:read_messages", "h-half:read_messages", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *reason = NULL;

	g_assert_true(lattice_plugin_manager_run_before_send(manager, "!r:x", "hello", &text, &reason));
	g_assert_cmpstr(text, ==, "HELLO [1]");
	g_assert_null(reason);
	g_clear_pointer(&text, g_free);
	/* the crashing plugin was isolated on the first message */
	expect_state(manager, "e-crash", LATTICE_PLUGIN_STATE_FAILED);

	g_assert_false(lattice_plugin_manager_run_before_send(manager, "!r:x", "my secret", &text, &reason));
	g_assert_null(text);
	g_assert_cmpstr(reason, ==, "c-veto: contains a secret");
	g_clear_pointer(&reason, g_free);

	g_assert_false(lattice_plugin_manager_run_before_send(manager, "!r:x", "nope", &text, &reason));
	g_assert_cmpstr(reason, ==, "c-veto: vetoed");
	g_clear_pointer(&reason, g_free);

	/* g-reader and h-half ran (the result above has neither's text) and
	 * a plugin without send_messages can still stop a send */
	expect_state(manager, "g-reader", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "h-half", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_false(lattice_plugin_manager_run_before_send(manager, "!r:x", "halt", &text, &reason));
	g_assert_null(text);
	g_assert_cmpstr(reason, ==, "h-half: reader may still veto");
	g_clear_pointer(&reason, g_free);

	/* veto outside before_send is refused */
	g_assert_null(run_command(manager, "/veto", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
}

/* commands: dispatch, unknown, duplicates, registration only while loading */
static void
test_commands(void)
{
	g_autofree gchar *root = test_plugin_root("cmds");
	g_autofree gchar *a = write_plugin(root, "a-first", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('echo', 'Echo it back')\n"
		"function on_command(ev) return ev.command .. ':' .. ev.args .. ':' .. ev.room_id end\n");
	g_autofree gchar *b = write_plugin(root, "b-dupe", "lua", "[\"commands\"]", "[\"command\"]",
		"local ok, err = pcall(lattice.register_command, 'echo', 'mine')\n"
		"assert(not ok)\n"
		"lattice.register_command('late', 'x')\n"
		"function plugin_register() lattice.register_command('fromreg', 'x') end\n"
		"function on_command(ev) lattice.register_command('later', 'x') end\n");
	g_autofree gchar *c = write_plugin(root, "c-badname", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('Bad Name', 'x')\nfunction on_command(ev) end\n");
	const gchar *grants[] = { "a-first:commands", "b-dupe:commands", "c-badname:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_auto(GStrv) commands = NULL;

	expect_state(manager, "a-first", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "b-dupe", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "c-badname", LATTICE_PLUGIN_STATE_FAILED);

	commands = lattice_plugin_manager_list_commands(manager);
	g_assert_cmpuint(g_strv_length(commands), ==, 3);
	g_assert_cmpstr(commands[0], ==, "echo");
	g_assert_cmpstr(commands[1], ==, "fromreg");
	g_assert_cmpstr(commands[2], ==, "late");
	g_assert_cmpstr(lattice_plugin_manager_get_command_description(manager, "echo"), ==, "Echo it back");

	g_assert_true(lattice_plugin_manager_is_command(manager, "/echo a b"));
	g_assert_false(lattice_plugin_manager_is_command(manager, "/nope"));
	g_assert_false(lattice_plugin_manager_is_command(manager, "echo"));
	g_assert_false(lattice_plugin_manager_is_command(manager, "//echo"));

	out = run_command(manager, "/echo   a b  ", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "echo:a b  :!room:example.org");
	g_clear_pointer(&out, g_free);

	out = run_command(manager, "/missing x", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);

	/* registering outside the load is refused, the plugin stays */
	out = run_command(manager, "/late", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED);
	expect_state(manager, "b-dupe", LATTICE_PLUGIN_STATE_LOADED);
}

/* The daemon and its clients each run the plugins: what one stores the
 * others have, and none undoes another's. */
static void
test_storage_shared(void)
{
	g_autofree gchar *root = test_plugin_root("storage-shared");
	g_autofree gchar *a = write_plugin(root, "shared", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
		"lattice.register_command('set', 'x')\n"
		"lattice.register_command('get', 'x')\n"
		"lattice.register_command('del', 'x')\n"
		"function on_command(ev)\n"
		"  local k, v = string.match(ev.args, '^(%S+)%s*(.*)$')\n"
		"  if ev.command == 'set' then lattice.storage_set(k, v) return 'ok' end\n"
		"  if ev.command == 'del' then lattice.storage_set(k, nil) return 'ok' end\n"
		"  return lattice.storage_get(k) or '<nil>'\n"
		"end\n");
	const gchar *grants[] = { "shared:commands", "shared:storage", NULL };
	g_autoptr(LatticePluginManager) one = test_manager(root, grants, 0, 0);
	g_autoptr(LatticePluginManager) two = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	guint i;

	(void)a;
	for (i = 0; i < 20; i++)
	{
		g_autofree gchar *first = g_strdup_printf("/set one%u %u", i, i);
		g_autofree gchar *second = g_strdup_printf("/set two%u %u", i, i);

		g_free(run_command(one, first, &error));
		g_free(run_command(two, second, &error));
		g_assert_no_error(error);
	}
	g_free(run_command(two, "/set gone soon", &error));
	lattice_plugin_manager_flush_storage(one);
	lattice_plugin_manager_flush_storage(two);
	g_free(run_command(two, "/del gone", &error));
	lattice_plugin_manager_flush_storage(two);
	lattice_plugin_manager_flush_storage(one);

	/* the file has both, and each hears of the other's */
	{
		g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", "shared.json", NULL);
		g_autofree gchar *text = NULL;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_null(strstr(text, "gone"));
		for (i = 0; i < 20; i++)
		{
			g_autofree gchar *first = g_strdup_printf("\"one%u\":\"%u\"", i, i);
			g_autofree gchar *second = g_strdup_printf("\"two%u\":\"%u\"", i, i);

			g_assert_nonnull(strstr(text, first));
			g_assert_nonnull(strstr(text, second));
		}
	}
	{
		gint64 deadline = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
		gboolean both = FALSE;

		while (!both)
		{
			g_autofree gchar *here = run_command(one, "/get two19", &error);
			g_autofree gchar *there = run_command(two, "/get one19", &error);

			both = g_strcmp0(here, "19") == 0 && g_strcmp0(there, "19") == 0;
			g_main_context_iteration(NULL, FALSE);
			g_usleep(1000);
			g_assert_cmpint(g_get_monotonic_time(), <, deadline);
		}
	}
}

/* The first plugin data ever: the directory is made after the watch on it
 * began, and what another process wrote until GIO finds it is heard of. */
static void
test_storage_first_folder(void)
{
	g_autofree gchar *root = test_plugin_root("storage-first");
	g_autofree gchar *data = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", NULL);
	g_autofree gchar *aside = g_strconcat(data, ".before", NULL);
	g_autofree gchar *a = write_plugin(root, "first", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
		"lattice.register_command('set', 'x')\n"
		"lattice.register_command('get', 'x')\n"
		"function on_command(ev)\n"
		"  local k, v = string.match(ev.args, '^(%S+)%s*(.*)$')\n"
		"  if ev.command == 'set' then lattice.storage_set(k, v) return 'ok' end\n"
		"  return lattice.storage_get(k) or '<nil>'\n"
		"end\n");
	const gchar *grants[] = { "first:commands", "first:storage", NULL };
	g_autoptr(LatticePluginManager) one = NULL;
	g_autoptr(LatticePluginManager) two = NULL;
	g_autoptr(GError) error = NULL;
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
	gboolean heard = FALSE;

	(void)a;
	/* of the tests before this one */
	if (g_file_test(data, G_FILE_TEST_IS_DIR))
		g_assert_cmpint(g_rename(data, aside), ==, 0);
	one = test_manager(root, grants, 0, 0);
	two = test_manager(root, grants, 0, 0);
	g_free(run_command(one, "/set mine 1", &error));
	g_assert_no_error(error);
	lattice_plugin_manager_flush_storage(one);
	g_free(run_command(two, "/set yours 2", &error));
	g_assert_no_error(error);
	lattice_plugin_manager_flush_storage(two);
	while (!heard)
	{
		g_autofree gchar *here = run_command(one, "/get yours", &error);

		heard = g_strcmp0(here, "2") == 0;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(1000);
		g_assert_cmpint(g_get_monotonic_time(), <, deadline);
	}
}

/* storage: per-plugin JSON, 0600, size-capped, denied without a grant */
static void
test_storage(void)
{
	g_autofree gchar *root = test_plugin_root("storage");
	static const gchar *source =
		"lattice.register_command('set', 'x')\n"
		"lattice.register_command('get', 'x')\n"
		"lattice.register_command('del', 'x')\n"
		"lattice.register_command('big', 'x')\n"
		"function on_command(ev)\n"
		"  local k, v = string.match(ev.args, '^(%S+)%s*(.*)$')\n"
		"  if ev.command == 'set' then lattice.storage_set(k, v) return 'ok' end\n"
		"  if ev.command == 'get' then return lattice.storage_get(k) or '<nil>' end\n"
		"  if ev.command == 'del' then lattice.storage_set(k, nil) return 'ok' end\n"
		"  if ev.command == 'big' then\n"
		"    lattice.storage_set('big1', string.rep('x', 200 * 1024))\n"
		"    lattice.storage_set('big2', string.rep('y', 200 * 1024))\n"
		"  end\n"
		"end\n";
	g_autofree gchar *a = write_plugin(root, "keeper", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
	                                   source);
	g_autofree gchar *b = write_plugin(root, "thief", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
		"lattice.register_command('steal', 'x')\n"
		"function on_command(ev) return lattice.storage_get('secret') or '<nil>' end\n");
	g_autofree gchar *c = write_plugin(root, "nostore", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('try', 'x')\n"
		"function on_command(ev) return lattice.storage_get('secret') end\n");
	const gchar *grants[] = { "keeper:commands", "keeper:storage", "thief:commands", "thief:storage",
	                          "nostore:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", "keeper.json", NULL);
	GStatBuf st;

	out = run_command(manager, "/set secret 42 and more", &error);
	g_assert_no_error(error);
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/get secret", &error);
	g_assert_cmpstr(out, ==, "42 and more");
	g_clear_pointer(&out, g_free);

	/* the file is written by the storage thread; a flush waits for it */
	lattice_plugin_manager_flush_storage(manager);
	g_assert_cmpint(g_stat(path, &st), ==, 0);
	g_assert_cmpint(st.st_mode & 0777, ==, 0600);

	/* another plugin's storage is its own */
	out = run_command(manager, "/steal", &error);
	g_assert_cmpstr(out, ==, "<nil>");
	g_clear_pointer(&out, g_free);

	/* no grant, no storage */
	out = run_command(manager, "/try", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* over the cap: refused, the old contents kept, the plugin still loaded */
	out = run_command(manager, "/big", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);
	out = run_command(manager, "/get secret", &error);
	g_assert_cmpstr(out, ==, "42 and more");
	g_clear_pointer(&out, g_free);
	expect_state(manager, "keeper", LATTICE_PLUGIN_STATE_LOADED);

	out = run_command(manager, "/del secret", &error);
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/get secret", &error);
	g_assert_cmpstr(out, ==, "<nil>");
	g_clear_pointer(&out, g_free);

	/* a corrupt store is an error, never silently replaced: found when
	 * the plugin loads, and every get and set fails with it */
	lattice_plugin_manager_flush_storage(manager);
	g_assert_true(g_file_set_contents(path, "[not an object", -1, NULL));
	lattice_plugin_manager_reload(manager);
	out = run_command(manager, "/get secret", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);
	out = run_command(manager, "/set secret again", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_IO);
	g_clear_error(&error);
	lattice_plugin_manager_flush_storage(manager);
	{
		g_autofree gchar *kept = NULL;

		g_assert_true(g_file_get_contents(path, &kept, NULL, NULL));
		g_assert_cmpstr(kept, ==, "[not an object");
	}
}

/* run the default main context until *@flag */
static void
spin_until(
	gboolean *flag
){
	while (!*flag)
		g_main_context_iteration(NULL, TRUE);
}

typedef struct
{
	gboolean  done;
	gboolean  ok;
	GError   *error;
} AsyncDone;

static void
on_loaded_async(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AsyncDone *done = user_data;

	done->ok = lattice_plugin_manager_load_all_finish(LATTICE_PLUGIN_MANAGER(source), result, &done->error);
	done->done = TRUE;
}

static void
on_flushed_async(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AsyncDone *done = user_data;

	done->ok = lattice_plugin_manager_flush_storage_finish(LATTICE_PLUGIN_MANAGER(source), result, &done->error);
	done->done = TRUE;
}

static void
on_loaded_signal(
	LatticePluginManager *manager,
	gpointer              user_data
){
	(void)manager;
	(*(guint *)user_data)++;
}

/*
 * Nothing a UI does blocks on the disk: plugins load on a worker (nothing
 * listed until the load finishes, a newer load replaces an older one),
 * storage reads answer from memory and writes reach the file through the
 * storage thread, and a reload sees writes that are still queued.
 */
static void
test_storage_async(void)
{
	g_autofree gchar *root = test_plugin_root("storage-async");
	g_autofree gchar *a = write_plugin(root, "counter", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
		"lattice.register_command('bump', 'x')\n"
		"lattice.register_command('n', 'x')\n"
		"function on_command(ev)\n"
		"  if ev.command == 'bump' then\n"
		"    for i = 1, 50 do\n"
		"      lattice.storage_set('n', tostring(tonumber(lattice.storage_get('n') or '0') + 1))\n"
		"    end\n"
		"  end\n"
		"  return lattice.storage_get('n') or '0'\n"
		"end\n");
	const gchar *grants[] = { "counter:commands", "counter:storage", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", "counter.json", NULL);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *text = NULL;
	AsyncDone first = { FALSE, FALSE, NULL };
	AsyncDone second = { FALSE, FALSE, NULL };
	AsyncDone flushed = { FALSE, FALSE, NULL };
	guint loaded = 0;

	g_signal_connect(manager, "loaded", G_CALLBACK(on_loaded_signal), &loaded);

	/* 50 writes in one call; reload at once, without a flush: the load
	 * reads the queued text, not the older file */
	out = run_command(manager, "/bump", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "50");
	g_clear_pointer(&out, g_free);

	lattice_plugin_manager_load_all_async(manager, NULL, on_loaded_async, &first);
	/* nothing is listed or callable until the worker's part is done */
	g_assert_false(lattice_plugin_manager_is_loaded(manager));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_plugin_manager_get_plugins(manager)), ==, 0);
	g_assert_false(lattice_plugin_manager_is_command(manager, "/n"));
	/* a second load replaces the first, which ends cancelled */
	lattice_plugin_manager_load_all_async(manager, NULL, on_loaded_async, &second);
	spin_until(&first.done);
	spin_until(&second.done);
	g_assert_false(first.ok);
	g_assert_error(first.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&first.error);
	g_assert_no_error(second.error);
	g_assert_true(second.ok);
	g_assert_cmpuint(loaded, ==, 1);
	g_assert_true(lattice_plugin_manager_is_loaded(manager));
	expect_state(manager, "counter", LATTICE_PLUGIN_STATE_LOADED);

	out = run_command(manager, "/n", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "50");
	g_clear_pointer(&out, g_free);

	/* the asynchronous flush: the file holds the last value */
	lattice_plugin_manager_flush_storage_async(manager, NULL, on_flushed_async, &flushed);
	spin_until(&flushed.done);
	g_assert_no_error(flushed.error);
	g_assert_true(flushed.ok);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "{\"n\":\"50\"}");

	/* reads come from memory: the file gone, the value is still there */
	g_assert_cmpint(g_unlink(path), ==, 0);
	out = run_command(manager, "/n", &error);
	g_assert_cmpstr(out, ==, "50");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/bump", &error);
	g_assert_cmpstr(out, ==, "100");
	lattice_plugin_manager_flush_storage(manager);
	g_clear_pointer(&text, g_free);
	g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
	g_assert_cmpstr(text, ==, "{\"n\":\"100\"}");

	/* an unload stops a load in flight */
	first.done = FALSE;
	lattice_plugin_manager_load_all_async(manager, NULL, on_loaded_async, &first);
	lattice_plugin_manager_unload_all(manager);
	spin_until(&first.done);
	g_assert_error(first.error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&first.error);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_plugin_manager_get_plugins(manager)), ==, 0);
}

/* config_get: ui.* only */
static void
test_config_get(void)
{
	g_autofree gchar *root = test_plugin_root("config");
	g_autofree gchar *a = write_plugin(root, "cfg", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command('cfg', 'x')\n"
		"function on_command(ev) return tostring(lattice.config_get(ev.args)) end\n");
	const gchar *grants[] = { "cfg:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;

	out = run_command(manager, "/cfg ui.theme", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "system");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/cfg ui.compact", &error);
	g_assert_cmpstr(out, ==, "false");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/cfg ui.nonexistent", &error);
	g_assert_cmpstr(out, ==, "nil");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/cfg plugins.grants", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	out = run_command(manager, "/cfg security.secret_backend", &error);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
}

/* hook payloads: message_received needs read_messages; room_opened and timer need nothing */
static void
test_hook_gating(void)
{
	g_autofree gchar *root = test_plugin_root("gating");
	g_autofree gchar *a = write_plugin(root, "watcher", "lua", "[\"read_messages\", \"storage\"]", all_hooks,
		"function on_command(ev) end\n"
		"function on_before_send(ev) end\n"
		"function on_message_received(ev) lattice.storage_set('msg', ev.body .. '/' .. ev.hook) end\n"
		"function on_room_opened(ev) lattice.storage_set('room', ev.room_id .. '/' .. tostring(ev.nested.n)) end\n"
		"function on_timer(ev) lattice.storage_set('timer', ev.name) end\n");
	const gchar *grants[] = { "watcher:storage", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	GVariantDict dict;
	GVariantDict nested;

	expect_state(manager, "watcher", LATTICE_PLUGIN_STATE_LOADED);
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "body", "s", "private");
	g_assert_cmpuint(lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED,
	                                                 g_variant_dict_end(&dict)), ==, 0);

	g_variant_dict_init(&nested, NULL);
	g_variant_dict_insert(&nested, "n", "i", 7);
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "room_id", "s", "!r:x");
	g_variant_dict_insert_value(&dict, "nested", g_variant_dict_end(&nested));
	g_assert_cmpuint(lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_ROOM_OPENED,
	                                                 g_variant_dict_end(&dict)), ==, 1);
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", "tick");
	g_assert_cmpuint(lattice_plugin_manager_dispatch(manager, LATTICE_PLUGIN_HOOK_TIMER,
	                                                 g_variant_dict_end(&dict)), ==, 1);
	{
		g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data",
		                                          "watcher.json", NULL);
		g_autofree gchar *text = NULL;

		lattice_plugin_manager_flush_storage(manager);
		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		g_assert_nonnull(strstr(text, "\"room\":\"!r:x/7\""));
		g_assert_nonnull(strstr(text, "\"timer\":\"tick\""));
		g_assert_null(strstr(text, "private"));
	}
}

/* the built-in Lua plugins load and work */
static void
test_builtin(void)
{
	g_autofree gchar *builtin = g_build_filename(LATTICE_SRCDIR, "data", "plugins", "builtin", NULL);
	const gchar *grants[] = { "hello-lua:commands", "hello-tallow:commands", "shout:read_messages", "shout:send_messages", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(builtin, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *text = NULL;

	expect_state(manager, "hello-lua", LATTICE_PLUGIN_STATE_LOADED);
	expect_state(manager, "shout", LATTICE_PLUGIN_STATE_LOADED);
	out = run_command(manager, "/hello", &error);
	g_assert_cmpstr(out, ==, "Hello, world!");
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/hello lattice", &error);
	g_assert_cmpstr(out, ==, "Hello, lattice!");
	g_assert_true(lattice_plugin_manager_run_before_send(manager, "!r:x", "!shout hello there", &text, NULL));
	g_assert_cmpstr(text, ==, "HELLO THERE");
	g_clear_pointer(&text, g_free);
	g_assert_true(lattice_plugin_manager_run_before_send(manager, "!r:x", "quiet", &text, NULL));
	g_assert_cmpstr(text, ==, "quiet");
}

/* the runtime object on its own: no vfunc ever reports false success */
static void
test_runtime_factory(void)
{
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticePluginRuntime) rt = NULL;

	g_assert_true(lattice_plugin_runtime_is_supported("lua"));
	g_assert_false(lattice_plugin_runtime_is_supported("python"));
	rt = lattice_plugin_runtime_new_for_name("python", NULL, &error);
	g_assert_null(rt);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	g_clear_error(&error);
	rt = lattice_plugin_runtime_new_for_name("lua", NULL, &error);
	g_assert_no_error(error);
	g_assert_true(LATTICE_IS_LUA_RUNTIME(rt));
	{
		GVariantDict dict;
		g_autoptr(GVariant) payload = NULL;

		g_variant_dict_init(&dict, NULL);
		payload = g_variant_ref_sink(g_variant_dict_end(&dict));
		g_assert_false(lattice_plugin_runtime_call_hook(rt, LATTICE_PLUGIN_HOOK_TIMER, payload, NULL, &error));
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN);
	}
	lattice_plugin_runtime_unload(rt);
}

static void
skip_lua(void)
{
	g_test_skip("built with LUA=0");
}

/*
 * The consent UI's library half: a requested but ungranted capability is
 * granted through plugins.grants (other entries kept), held after a
 * reload, and taken back; unknown names are refused.
 */
static void
test_grant_changes(void)
{
	g_autofree gchar *root = test_plugin_root("grants");
	g_autofree gchar *a = write_plugin(root, "asker", "lua", "[\"send_messages\", \"notify\"]", "[]", "\n");
	const gchar *grants[] = { "other:storage", "asker:notify", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) held = NULL;
	g_auto(GStrv) list = NULL;
	LatticePlugin *plugin;

	plugin = expect_state(manager, "asker", LATTICE_PLUGIN_STATE_LOADED);
	held = lattice_plugin_get_granted_capabilities(plugin);
	g_assert_true(g_strv_contains((const gchar * const *)held, "notify"));
	g_assert_false(g_strv_contains((const gchar * const *)held, "send_messages"));
	g_clear_pointer(&held, g_strfreev);
	g_assert_false(lattice_plugin_manager_is_granted(manager, "asker", "send_messages"));
	g_assert_cmpstr(lattice_plugin_capability_describe("send_messages"), !=, "");
	g_assert_cmpstr(lattice_plugin_capability_describe("bogus"), ==, "");

	/* grant: the entry is added, the others kept; it holds after a reload */
	g_assert_true(lattice_plugin_manager_set_granted(manager, "asker", "send_messages", TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_plugin_manager_is_granted(manager, "asker", "send_messages"));
	list = lattice_config_get_string_list(lattice_plugin_manager_get_config(manager), "plugins.grants");
	g_assert_cmpuint(g_strv_length(list), ==, 3);
	g_assert_true(g_strv_contains((const gchar * const *)list, "other:storage"));
	g_clear_pointer(&list, g_strfreev);
	held = lattice_plugin_get_granted_capabilities(plugin);
	g_assert_false(g_strv_contains((const gchar * const *)held, "send_messages"));
	g_clear_pointer(&held, g_strfreev);
	lattice_plugin_manager_reload(manager);
	plugin = expect_state(manager, "asker", LATTICE_PLUGIN_STATE_LOADED);
	held = lattice_plugin_get_granted_capabilities(plugin);
	g_assert_true(g_strv_contains((const gchar * const *)held, "send_messages"));
	g_clear_pointer(&held, g_strfreev);

	/* twice is once; revoking removes only that entry */
	g_assert_true(lattice_plugin_manager_set_granted(manager, "asker", "send_messages", TRUE, &error));
	g_assert_true(lattice_plugin_manager_set_granted(manager, "asker", "notify", FALSE, &error));
	list = lattice_config_get_string_list(lattice_plugin_manager_get_config(manager), "plugins.grants");
	g_assert_cmpuint(g_strv_length(list), ==, 2);
	g_assert_false(g_strv_contains((const gchar * const *)list, "asker:notify"));

	/* refusals */
	g_assert_false(lattice_plugin_manager_set_granted(manager, "asker", "root", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_plugin_manager_set_granted(manager, "../evil", "notify", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
}

/* manager-level notify: plugin|title|body */
static void
on_manager_notify(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *body,
	gpointer              user_data
){
	g_ptr_array_add(user_data, g_strdup_printf("%s|%s|%s", plugin_id, title, body));
}

static gboolean
wait_for(
	GPtrArray   *lines,
	const gchar *wanted,
	guint        seconds
){
	gint64 until = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;
	guint i;

	while (g_get_monotonic_time() < until)
	{
		for (i = 0; i < lines->len; i++)
			if (g_str_has_prefix(lines->pdata[i], wanted))
				return TRUE;
		g_main_context_iteration(NULL, FALSE);
		g_usleep(2000);
	}
	return FALSE;
}

/*
 * Plugin timers and the network capability: a one-shot timer calls
 * on_timer with its name, a repeating one keeps firing until cancelled;
 * timers need the hook; http_get needs `network` and the hook, takes
 * https:// only and goes through matrix.proxy (here a closed port on
 * 127.0.0.1, so nothing leaves the machine and the answer is status 0).
 */
static void
test_timers_and_network(void)
{
	g_autofree gchar *root = test_plugin_root("timers");
	g_autofree gchar *a = write_plugin(root, "ticker", "lua", "[\"commands\", \"notify\"]",
	                                   "[\"command\", \"timer\"]",
	                                   "lattice.register_command('tick', 'x')\n"
	                                   "lattice.register_command('stop', 'x')\n"
	                                   "lattice.register_command('bad', 'x')\n"
	                                   "local fired = 0\n"
	                                   "function on_command(ev)\n"
	                                   "  if ev.command == 'tick' then lattice.set_timer('once', 1) "
	                                   "lattice.set_timer('again', 1, true) return 'set' end\n"
	                                   "  if ev.command == 'stop' then lattice.cancel_timer('again') return 'stopped' end\n"
	                                   "  if ev.command == 'bad' then lattice.set_timer('x', 0) end\n"
	                                   "end\n"
	                                   "function on_timer(ev)\n"
	                                   "  if ev.name == 'again' then fired = fired + 1 end\n"
	                                   "  lattice.notify('timer', ev.name .. ':' .. fired)\n"
	                                   "end\n");
	g_autofree gchar *b = write_plugin_extra(root, "fetcher", "lua", "[\"commands\", \"notify\", \"network\"]",
	                                   "[\"command\", \"http_response\"]",
	                                   "network: [\"https://example.org\"]\n",
	                                   "lattice.register_command('fetch', 'x')\n"
	                                   "lattice.register_command('plain', 'x')\n"
	                                   "lattice.register_command('other', 'x')\n"
	                                   "lattice.register_command('post', 'x')\n"
	                                   "function on_command(ev)\n"
	                                   "  if ev.command == 'fetch' then return lattice.http_get('https://example.org/x') end\n"
	                                   "  if ev.command == 'plain' then return lattice.http_get('http://example.org/') end\n"
	                                   "  if ev.command == 'other' then return lattice.http_get('https://example.com/') end\n"
	                                   "  if ev.command == 'post' then return lattice.http_post('https://example.org/api', '{}') end\n"
	                                   "end\n"
	                                   "function on_http_response(ev)\n"
	                                   "  lattice.notify('http', ev.name .. ' ' .. ev.args)\n"
	                                   "end\n");
	g_autofree gchar *c = write_plugin(root, "nohook", "lua", "[\"commands\"]", "[\"command\"]",
	                                   "lattice.register_command('sneak', 'x')\n"
	                                   "function on_command(ev) lattice.set_timer('x', 1) end\n");
	const gchar *grants[] = { "ticker:commands", "ticker:notify", "fetcher:commands", "fetcher:notify",
	                          "nohook:commands", NULL };
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GPtrArray) notes = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *path[] = { root, NULL };

	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	g_assert_true(lattice_config_set_string(config, "matrix.proxy", "http://127.0.0.1:1", NULL));
	manager = lattice_plugin_manager_new(config);
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);
	g_signal_connect(manager, "notification", G_CALLBACK(on_manager_notify), notes);

	/* timers: the one-shot fires once, the repeating one until cancelled */
	out = run_command(manager, "/tick", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "set");
	g_clear_pointer(&out, g_free);
	g_assert_true(wait_for(notes, "ticker|timer|once", 5));
	g_assert_true(wait_for(notes, "ticker|timer|again:2", 5));
	out = run_command(manager, "/stop", &error);
	g_clear_pointer(&out, g_free);
	g_ptr_array_set_size(notes, 0);
	g_assert_false(wait_for(notes, "ticker|timer|again", 2));
	out = run_command(manager, "/bad", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	out = run_command(manager, "/sneak", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* network without the capability: denied */
	out = run_command(manager, "/fetch", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);

	/* granted: https only, through the proxy (closed: status 0) */
	g_assert_true(lattice_plugin_manager_set_granted(manager, "fetcher", "network", TRUE, &error));
	lattice_plugin_manager_reload(manager);
	out = run_command(manager, "/plain", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* a site the manifest does not list: denied, granted or not */
	out = run_command(manager, "/other", &error);
	g_assert_null(out);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	out = run_command(manager, "/post", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(out, "req-"));
	g_clear_pointer(&out, g_free);
	out = run_command(manager, "/fetch", &error);
	g_assert_no_error(error);
	g_assert_true(g_str_has_prefix(out, "req-"));
	{
		g_autofree gchar *wanted = g_strdup_printf("fetcher|http|%s 0", out);

		g_assert_true(wait_for(notes, wanted, 30));
	}
}

/*
 * A one-shot timer set again from inside its own on_timer, this time
 * repeating.  The one-shot is freed before the hook runs, and the new
 * timer may be given the address it had: the old source then looked like
 * the new timer's and kept firing beside it, and went on firing into
 * freed memory once the timer was cancelled.  So: one fire a period, never
 * two at once, and none after the cancel.
 */
static void
test_timer_rearmed_in_hook(void)
{
	g_autofree gchar *root = test_plugin_root("rearm");
	/* several timers at once: each freed one-shot is a chance for the
	 * timer set in its hook to be given the same address */
	g_autofree gchar *a = write_plugin(root, "rearm", "lua", "[\"commands\", \"notify\"]",
	                                   "[\"command\", \"timer\"]",
	                                   "lattice.register_command('go', 'x')\n"
	                                   "lattice.register_command('stop', 'x')\n"
	                                   "local n = {}\n"
	                                   "function on_command(ev)\n"
	                                   "  for i = 1, 8 do\n"
	                                   "    if ev.command == 'go' then lattice.set_timer('x' .. i, 1) end\n"
	                                   "    if ev.command == 'stop' then lattice.cancel_timer('x' .. i) end\n"
	                                   "  end\n"
	                                   "  return ev.command\n"
	                                   "end\n"
	                                   "function on_timer(ev)\n"
	                                   "  n[ev.name] = (n[ev.name] or 0) + 1\n"
	                                   "  lattice.notify('timer', ev.name .. ':' .. n[ev.name])\n"
	                                   "  if n[ev.name] == 1 then lattice.set_timer(ev.name, 1, true) end\n"
	                                   "end\n");
	const gchar *grants[] = { "rearm:commands", "rearm:notify", NULL };
	g_autoptr(LatticeConfig) config = lattice_config_new();
	g_autoptr(LatticePluginManager) manager = NULL;
	g_autoptr(GPtrArray) notes = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	const gchar *path[] = { root, NULL };
	guint i;

	g_assert_true(lattice_config_set_string_list(config, "plugins.grants", grants, NULL));
	manager = lattice_plugin_manager_new(config);
	lattice_plugin_manager_set_search_path(manager, path);
	test_turn_on_all(manager);
	g_signal_connect(manager, "notification", G_CALLBACK(on_manager_notify), notes);

	out = run_command(manager, "/go", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "go");
	g_clear_pointer(&out, g_free);
	for (i = 1; i <= 8; i++)
	{
		g_autofree gchar *first = g_strdup_printf("rearm|timer|x%u:1", i);
		g_autofree gchar *second = g_strdup_printf("rearm|timer|x%u:2", i);

		g_assert_true(wait_for(notes, first, 5));
		g_assert_true(wait_for(notes, second, 5));
	}
	/* everything that was due with the second fires has run: a second
	 * source on a timer would have fired with them */
	for (i = 0; i < 200; i++)
		g_main_context_iteration(NULL, FALSE);
	for (i = 1; i <= 8; i++)
	{
		g_autofree gchar *third = g_strdup_printf("rearm|timer|x%u:3", i);

		g_assert_false(wait_for(notes, third, 0));
	}
	g_assert_true(wait_for(notes, "rearm|timer|x1:3", 5));

	/* cancelled: nothing fires any more (and nothing reads a freed timer) */
	out = run_command(manager, "/stop", &error);
	g_assert_no_error(error);
	g_clear_pointer(&out, g_free);
	g_ptr_array_set_size(notes, 0);
	g_assert_false(wait_for(notes, "rearm|timer|", 3));
}

/* lattice.json_get / json_count / uri_escape / local_time compute
 * without a capability; lattice.show needs `commands` */
static void
on_lua_show(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *title,
	const gchar          *text,
	gpointer              user_data
){
	(void)manager;
	(void)plugin_id;
	*(gchar **)user_data = g_strdup_printf("%s|%s", title, text);
}

static void
test_helpers(void)
{
	g_autofree gchar *root = test_plugin_root("lua-helpers");
	g_autofree gchar *dir = write_plugin(root, "helpers", "lua", "[\"commands\"]", "[\"command\"]",
		"lattice.register_command(\"h\", \"helpers\")\n"
		"function on_command(ev)\n"
		"  local doc = '{\"records\":[{\"id\":7,\"name\":\"A\\\\\"b\",\"ok\":true,\"n\":null}],\"total\":1}'\n"
		"  if ev.args == 'show' then lattice.show('Title', 'line one\\nline\\ttwo\\1') return nil end\n"
		"  return table.concat({ lattice.json_get(doc, 'records.0.id'), lattice.json_get(doc, 'records.0.name'),\n"
		"    lattice.json_get(doc, 'records.0.ok'), tostring(lattice.json_get(doc, 'records.0.n')),\n"
		"    tostring(lattice.json_get(doc, 'records.9.id')), tostring(lattice.json_count(doc, 'records')),\n"
		"    tostring(lattice.json_count(doc, 'total')), tostring(lattice.json_get('not json', '')),\n"
		"    lattice.uri_escape('a b/c&d'), tostring(#lattice.local_time()) }, ',')\n"
		"end\n");
	const gchar *grants[] = { "helpers:commands", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *out = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *none = NULL;

	expect_state(manager, "helpers", LATTICE_PLUGIN_STATE_LOADED);
	out = run_command(manager, "/h", &error);
	g_assert_no_error(error);
	g_assert_cmpstr(out, ==, "7,A\"b,true,nil,nil,1,-1,nil,a%20b%2Fc%26d,16");
	g_signal_connect(manager, "show", G_CALLBACK(on_lua_show), &shown);
	none = run_command(manager, "/h show", &error);
	g_assert_no_error(error);
	/* lines and tabs kept, other control characters gone */
	g_assert_cmpstr(shown, ==, "Title|line one\nline\ttwo");
	(void)dir;
}

/* counts the effects that reach the frontends */
static void
on_effect(
	LatticePluginManager *manager,
	const gchar          *plugin_id,
	const gchar          *a,
	const gchar          *b,
	gpointer              user_data
){
	(void)manager;
	(void)plugin_id;
	(void)a;
	(void)b;
	(*(guint *)user_data)++;
}

static void
on_effect_picker(
	LatticePluginManager *manager,
	LatticeMediaPicker   *picker,
	gpointer              user_data
){
	(void)manager;
	g_assert_true(LATTICE_IS_MEDIA_PICKER(picker));
	(*(guint *)user_data)++;
}

/*
 * What waits for the end of a call is lattice's memory: a loop over any
 * call that queues something is refused past 128 of them or 4 MiB, keeps
 * the plugin, and starts afresh with the next call.  Commands are capped
 * as well.
 */
static void
test_effect_caps(void)
{
	g_autofree gchar *root = test_plugin_root("effects");
	g_autofree gchar *a = write_plugin_extra(root, "flood", "lua",
		"[\"commands\", \"notify\", \"widgets\", \"network\", \"media\"]",
		"[\"command\", \"widget\", \"http_response\"]",
		"network:\n  - \"https://pictures.invalid\"\n"
		"widgets:\n  - id: \"w\"\n    name: \"W\"\n    contexts: [\"dashboard\"]\n",
		"lattice.register_command('fx', 'x')\n"
		"local big = string.rep('x', 65536)\n"
		"local fx = {\n"
		"  show = function() lattice.show('t', 'x') end,\n"
		"  bytes = function() lattice.show('t', big) end,\n"
		"  notify = function() lattice.notify('t', 'x') end,\n"
		"  widget = function() lattice.widget_update('w1', { kind = 'text', text = 'x' }) end,\n"
		"  picker = function() lattice.media_picker_open('t') end,\n"
		"}\n"
		"function on_widget(ev) return nil end\n"
		"function on_http_response(ev) end\n"
		"function on_command(ev)\n"
		"  local n, ok, err = 0, true, nil\n"
		"  while ok and n < 5000 do\n"
		"    ok, err = pcall(fx[ev.args])\n"
		"    if ok then n = n + 1 end\n"
		"  end\n"
		"  return n .. ' ' .. tostring(err)\n"
		"end\n");
	g_autofree gchar *b = write_plugin(root, "many", "lua", "[\"commands\"]", "[\"command\"]",
		"for i = 1, 100000 do lattice.register_command('c' .. i, 'x') end\n"
		"function on_command(ev) end\n");
	static const struct { const gchar *what; guint n; } cases[] = {
		{ "show", 128 }, { "bytes", 63 }, { "notify", 128 }, { "widget", 128 }, { "picker", 128 }, { "show", 128 }
	};
	g_autoptr(LatticePluginManager) manager = test_manager(root, NULL, 0, 0);
	g_autoptr(GError) error = NULL;
	guint seen = 0;
	guint i;

	g_assert_true(lattice_plugin_manager_approve(manager, lattice_plugin_manager_lookup(manager, "flood"), &error));
	g_assert_no_error(error);
	g_assert_true(lattice_plugin_manager_approve(manager, lattice_plugin_manager_lookup(manager, "many"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(manager);
	expect_state(manager, "flood", LATTICE_PLUGIN_STATE_LOADED);
	g_assert_nonnull(strstr(lattice_plugin_get_state_reason(expect_state(manager, "many",
	                                                                    LATTICE_PLUGIN_STATE_FAILED)),
	                        "at most 64 commands"));
	g_signal_connect(manager, "show", G_CALLBACK(on_effect), &seen);
	g_signal_connect(manager, "notification", G_CALLBACK(on_effect), &seen);
	g_signal_connect(manager, "widget-update", G_CALLBACK(on_effect), &seen);
	g_signal_connect(manager, "media-picker", G_CALLBACK(on_effect_picker), &seen);
	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autofree gchar *line = g_strdup_printf("/fx %s", cases[i].what);
		g_autofree gchar *want = g_strdup_printf("%u ", cases[i].n);
		g_autofree gchar *out = NULL;

		seen = 0;
		out = run_command(manager, line, &error);
		g_assert_no_error(error);
		if (!g_str_has_prefix(out, want) || strstr(out, "one call shows") == NULL)
			g_error("%s: %s", cases[i].what, out);
		/* of the pickers only the last is open */
		g_assert_cmpuint(seen, ==, strcmp(cases[i].what, "picker") == 0 ? 1 : cases[i].n);
		expect_state(manager, "flood", LATTICE_PLUGIN_STATE_LOADED);
	}
}

/* every warning ends a test, but the ones about the write that has to fail */
static gboolean
warning_is_fatal(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)level;
	(void)user_data;
	return strstr(message, "was not written") == NULL;
}

/* GTest's own handler would report a failure for it all the same */
static void
on_expected_warning(
	const gchar    *domain,
	GLogLevelFlags  level,
	const gchar    *message,
	gpointer        user_data
){
	(void)domain;
	(void)level;
	(void)user_data;
	g_printerr("expected: %s\n", message);
}

/*
 * A write that failed is not lost: the plugin still has the key, and the
 * next write or flush puts it into the file with the rest.
 */
static void
test_storage_retry(void)
{
	g_autofree gchar *root = test_plugin_root("storage-retry");
	g_autofree gchar *a = write_plugin(root, "retry", "lua", "[\"commands\", \"storage\"]", "[\"command\"]",
		"lattice.register_command('rset', 'x')\n"
		"lattice.register_command('rget', 'x')\n"
		"function on_command(ev)\n"
		"  local k, v = string.match(ev.args, '^(%S+)%s*(.*)$')\n"
		"  if ev.command == 'rset' then lattice.storage_set(k, v) return 'ok' end\n"
		"  return lattice.storage_get(k) or '<nil>'\n"
		"end\n");
	const gchar *grants[] = { "retry:commands", "retry:storage", NULL };
	g_autoptr(LatticePluginManager) manager = test_manager(root, grants, 0, 0);
	g_autofree gchar *path = g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", "retry.json", NULL);
	g_autofree gchar *moved = g_strconcat(path, ".away", NULL);
	g_autofree gchar *blocker = g_build_filename(path, "x", NULL);
	g_autoptr(GError) error = NULL;
	gint64 until;
	guint handler;
	guint round;

	g_test_log_set_fatal_handler(warning_is_fatal, NULL);
	handler = g_log_set_handler("Lattice", G_LOG_LEVEL_WARNING | G_LOG_FLAG_FATAL, on_expected_warning, NULL);
	/* round 0: the next write brings the lost key back; round 1: a flush does */
	for (round = 0; round < 2; round++)
	{
		g_autofree gchar *text = NULL;
		g_autofree gchar *here = NULL;
		g_autofree gchar *set = g_strdup_printf("/rset a%u kept", round);
		g_autofree gchar *get = g_strdup_printf("/rget a%u", round);
		g_autofree gchar *member = g_strdup_printf("\"a%u\":\"kept\"", round);

		/* a directory where the file goes: it cannot be renamed over */
		if (g_file_test(path, G_FILE_TEST_EXISTS))
			g_assert_cmpint(g_rename(path, moved), ==, 0);
		g_assert_cmpint(g_mkdir_with_parents(blocker, 0700), ==, 0);
		g_free(run_command(manager, set, &error));
		g_assert_no_error(error);
		lattice_plugin_manager_flush_storage(manager);
		g_assert_true(g_file_test(path, G_FILE_TEST_IS_DIR));
		g_assert_cmpint(g_rmdir(blocker), ==, 0);
		g_assert_cmpint(g_rmdir(path), ==, 0);
		if (g_file_test(moved, G_FILE_TEST_EXISTS))
			g_assert_cmpint(g_rename(moved, path), ==, 0);

		if (round == 0)
			g_free(run_command(manager, "/rset b too", &error));
		g_assert_no_error(error);
		lattice_plugin_manager_flush_storage(manager);
		g_assert_true(g_file_get_contents(path, &text, NULL, &error));
		g_assert_no_error(error);
		g_assert_nonnull(strstr(text, member));
		g_assert_nonnull(strstr(text, "\"b\":\"too\""));
		g_assert_nonnull(strstr(text, "\"a0\":\"kept\""));
		/* and memory, once the news of the file came in */
		until = g_get_monotonic_time() + G_USEC_PER_SEC / 4;
		while (g_get_monotonic_time() < until)
		{
			g_main_context_iteration(NULL, FALSE);
			g_usleep(1000);
		}
		here = run_command(manager, get, &error);
		g_assert_cmpstr(here, ==, "kept");
	}
	g_log_remove_handler("Lattice", handler);
}

/* a proxy that only counts who comes, and hangs up */
static gboolean
on_proxy_connection(
	GSocketService    *service,
	GSocketConnection *connection,
	GObject           *source,
	gpointer           user_data
){
	(void)service;
	(void)source;
	(*(guint *)user_data)++;
	g_io_stream_close(G_IO_STREAM(connection), NULL, NULL);
	return TRUE;
}

/*
 * matrix.proxy set while lattice runs holds for a plugin's next request,
 * although the plugins' session exists already; another one replaces it,
 * and one that cannot be used means no network.
 */
static void
test_proxy_change(void)
{
	g_autofree gchar *root = test_plugin_root("proxy-change");
	g_autofree gchar *a = write_plugin_extra(root, "px", "lua", "[\"commands\", \"network\"]",
		"[\"command\", \"http_response\"]",
		"network:\n  - \"https://site.invalid\"\n  - \"http://127.0.0.1:1\"\n",
		"lattice.register_command('px', 'x')\n"
		"local n = 0\n"
		"function on_http_response(ev) n = n + 1 end\n"
		"function on_command(ev)\n"
		"  if ev.args == '' then return tostring(n) end\n"
		"  return lattice.http_get(ev.args)\n"
		"end\n");
	const gchar *requests[] = { "/px http://127.0.0.1:1/", "/px https://site.invalid/", "/px https://site.invalid/" };
	const guint expected[][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 } };
	g_autoptr(LatticePluginManager) manager = test_manager(root, NULL, 0, 0);
	LatticeConfig *config = lattice_plugin_manager_get_config(manager);
	guint hits[2] = { 0, 0 };
	GSocketService *proxies[2];
	g_autoptr(GError) error = NULL;
	g_autofree gchar *refused = NULL;
	guint i;

	g_assert_true(lattice_plugin_manager_approve(manager, lattice_plugin_manager_lookup(manager, "px"), &error));
	g_assert_no_error(error);
	lattice_plugin_manager_load_all(manager);
	for (i = 0; i < 3; i++)
	{
		g_autofree gchar *id = NULL;
		g_autofree gchar *want = g_strdup_printf("%u", i + 1);
		gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
		gboolean answered = FALSE;

		if (i > 0)
		{
			g_autoptr(GInetAddress) loopback = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
			g_autoptr(GSocketAddress) any = g_inet_socket_address_new(loopback, 0);
			g_autoptr(GSocketAddress) bound = NULL;
			g_autofree gchar *uri = NULL;

			proxies[i - 1] = g_socket_service_new();
			g_assert_true(g_socket_listener_add_address(G_SOCKET_LISTENER(proxies[i - 1]), any, G_SOCKET_TYPE_STREAM,
			                                            G_SOCKET_PROTOCOL_TCP, NULL, &bound, &error));
			g_signal_connect(proxies[i - 1], "incoming", G_CALLBACK(on_proxy_connection), &hits[i - 1]);
			uri = g_strdup_printf("http://127.0.0.1:%u",
			                      g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(bound)));
			g_assert_true(lattice_config_set_string(config, "matrix.proxy", uri, &error));
		}
		id = run_command(manager, requests[i], &error);
		g_assert_no_error(error);
		while (!answered && g_get_monotonic_time() < until)
		{
			g_autofree gchar *n = NULL;

			g_main_context_iteration(NULL, FALSE);
			g_usleep(1000);
			n = run_command(manager, "/px", &error);
			answered = g_strcmp0(n, want) == 0;
		}
		g_assert_true(answered);
		/* libsoup may knock twice at a proxy that hangs up: whether, not how often */
		g_assert_cmpuint(MIN(hits[0], 1), ==, expected[i][0]);
		g_assert_cmpuint(MIN(hits[1], 1), ==, expected[i][1]);
	}

	/* fail closed, the session of the last proxy notwithstanding */
	g_assert_true(lattice_config_set_string(config, "matrix.proxy", "ftp://127.0.0.1:1", &error));
	refused = run_command(manager, "/px https://site.invalid/", &error);
	g_assert_null(refused);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG);
	for (i = 0; i < 2; i++)
	{
		g_socket_service_stop(proxies[i]);
		g_object_unref(proxies[i]);
	}
}

int
main(
	int   argc,
	char *argv[]
){
	g_test_init(&argc, &argv, NULL);
	if (!lattice_plugin_runtime_is_supported("lua"))
	{
		g_test_add_func("/plugin/lua/skipped", skip_lua);
		return g_test_run();
	}
	g_test_add_func("/plugin/lua/sandbox-escapes", test_sandbox_escapes);
	g_test_add_func("/plugin/lua/bytecode-entry", test_bytecode_entry);
	g_test_add_func("/plugin/lua/global-index-hook", test_global_index_hook);
	g_test_add_func("/plugin/lua/instruction-limit", test_instruction_limit);
	g_test_add_func("/plugin/lua/budget-everywhere", test_budget_everywhere);
	g_test_add_func("/plugin/lua/budget-everywhere/child/subprocess", test_budget_everywhere_child);
	g_test_add_func("/plugin/lua/xpcall", test_xpcall);
	g_test_add_func("/plugin/lua/memory-limit", test_memory_limit);
	g_test_add_func("/plugin/lua/full-heap", test_full_heap);
	g_test_add_func("/plugin/lua/full-heap/child/subprocess", test_full_heap_child);
	g_test_add_func("/plugin/lua/error-isolation", test_error_isolation);
	g_test_add_func("/plugin/lua/capabilities", test_capabilities);
	g_test_add_func("/plugin/lua/before-send-chain", test_before_send_chain);
	g_test_add_func("/plugin/lua/commands", test_commands);
	g_test_add_func("/plugin/lua/storage", test_storage);
	g_test_add_func("/plugin/lua/storage-shared", test_storage_shared);
	g_test_add_func("/plugin/lua/storage-first-folder", test_storage_first_folder);
	g_test_add_func("/plugin/lua/storage-async", test_storage_async);
	g_test_add_func("/plugin/lua/config-get", test_config_get);
	g_test_add_func("/plugin/lua/hook-gating", test_hook_gating);
	g_test_add_func("/plugin/lua/builtin", test_builtin);
	g_test_add_func("/plugin/lua/runtime-factory", test_runtime_factory);
	g_test_add_func("/plugin/lua/grant-changes", test_grant_changes);
	g_test_add_func("/plugin/lua/timers-and-network", test_timers_and_network);
	g_test_add_func("/plugin/lua/timer-rearmed-in-hook", test_timer_rearmed_in_hook);
	g_test_add_func("/plugin/lua/helpers", test_helpers);
	g_test_add_func("/plugin/lua/effect-caps", test_effect_caps);
	g_test_add_func("/plugin/lua/storage-retry", test_storage_retry);
	g_test_add_func("/plugin/lua/proxy-change", test_proxy_change);
	return g_test_run();
}
