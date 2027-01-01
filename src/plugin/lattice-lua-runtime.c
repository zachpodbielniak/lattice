/* lattice-lua-runtime.c - sandboxed LuaJIT plugins
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One lua_State per plugin, built so that a hostile plugin can do nothing
 * but compute and call the `lattice` host API:
 *
 * - Libraries: base (with coroutine), table, string, math and bit only.
 *   io, os (but os.time, os.clock, os.date), package/require, debug, ffi
 *   and jit are never opened, so there is no file, process, environment,
 *   FFI or native-module access.
 * - Removed from base: dofile, loadfile, getfenv, setfenv, gcinfo and the
 *   stock load/loadstring; string.dump is gone too.  `load`/`loadstring`
 *   are replaced by a text-only loader (mode "t"): precompiled bytecode,
 *   which LuaJIT does not verify, can never be loaded.  collectgarbage
 *   keeps only "count", "collect" and "step".
 * - The JIT compiler is off (compiled traces skip count hooks); a count
 *   hook enforces plugins.lua_max_instructions per call.  Once over, the
 *   hook fires on every instruction, so a pcall in the plugin that
 *   swallows the error gets another one at once.  LuaJIT runs an xpcall
 *   message handler with its hooks off when the error came from the hook,
 *   so xpcall is replaced by one whose handler never runs plugin code once
 *   the call is over (guarded_handler()).
 * - A custom allocator enforces plugins.lua_max_memory_mb for the whole
 *   state: an allocation past the limit fails (LUA_ERRMEM), and a call
 *   that hit the limit fails even if the plugin caught the error.
 * - Every call goes through lua_pcall with a traceback handler; nothing a
 *   plugin does unwinds into lattice.  Whatever allocates around it runs
 *   protected as well: at the memory limit an unprotected error would end
 *   the process.
 * - `lattice` is a read-only proxy table; print() goes to lattice.log().
 *
 * C functions called from Lua never hold g_auto* resources across a Lua
 * error (lua_error unwinds with longjmp and skips cleanup attributes):
 * they compute, free, then raise.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <json-glib/json-glib.h>

#ifdef LATTICE_HAVE_LUA
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <luajit.h>
#endif

/* instructions between two count-hook runs while under budget */
#define LUA_HOOK_STEP (1000)
/* nesting depth when converting a hook payload into Lua tables */
#define LUA_PAYLOAD_DEPTH (16)

/**
 * LatticeLuaRuntime:
 *
 * A #LatticePluginRuntime running one Lua plugin on LuaJIT, sandboxed.
 */
struct _LatticeLuaRuntime
{
	GObject        parent_instance;

	gint64         max_instructions;
	gsize          max_memory;
	LatticePlugin *plugin; /* borrowed: the plugin owns its runtime */

#ifdef LATTICE_HAVE_LUA
	lua_State     *L;
	gsize          used;
	gint64         executed;
	gint           hook_step;
	gboolean       over_budget;
	gboolean       over_memory;
	GError        *host_error; /* the last host-function error of a call */
	gboolean       prepared;   /* the compiled chunk is on the stack, not run */
	gint           traceback;  /* registry reference of traceback_handler() */
#endif
};

static void lattice_lua_runtime_iface_init(LatticePluginRuntimeInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeLuaRuntime, lattice_lua_runtime, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_PLUGIN_RUNTIME,
                                                    lattice_lua_runtime_iface_init))

#ifdef LATTICE_HAVE_LUA

/* ── allocator and budget ────────────────────────────────────────────── */

/*
 * lua_alloc:
 *
 * The state's allocator: accounts every byte and refuses growth past the
 * limit.  Shrinking never fails (Lua requires it).
 */
static void *
lua_alloc(
	void   *ud,
	void   *ptr,
	size_t  osize,
	size_t  nsize
){
	LatticeLuaRuntime *self;
	gsize old;
	void *grown;

	self = ud;
	old = ptr != NULL ? osize : 0;
	if (nsize == 0)
	{
		free(ptr);
		self->used -= old;
		return NULL;
	}
	if (nsize > old && self->used - old + nsize > self->max_memory)
	{
		self->over_memory = TRUE;
		return NULL;
	}
	grown = realloc(ptr, nsize);
	if (grown == NULL)
		return nsize <= old ? ptr : NULL;
	self->used = self->used - old + nsize;
	return grown;
}

static LatticeLuaRuntime *
runtime_from_state(
	lua_State *L
){
	void *ud = NULL;

	lua_getallocf(L, &ud);
	return ud;
}

/*
 * count_hook:
 *
 * Adds the instructions run since the last hook; past the budget it
 * raises, and from then on runs at every instruction so the error cannot
 * be swallowed for long.
 */
static void
count_hook(
	lua_State *L,
	lua_Debug *ar
){
	LatticeLuaRuntime *self;

	(void)ar;
	self = runtime_from_state(L);
	self->executed += self->hook_step;
	if (self->executed <= self->max_instructions)
		return;
	self->over_budget = TRUE;
	self->hook_step = 1;
	lua_sethook(L, count_hook, LUA_MASKCOUNT, 1);
	luaL_error(L, "instruction limit exceeded");
}

/* the message handler: the error with a traceback, while the stack is there */
static int
traceback_handler(
	lua_State *L
){
	const char *message;

	message = lua_tostring(L, 1);
	if (message == NULL)
		message = "(error object is not a string)";
	luaL_traceback(L, L, message, 1);
	return 1;
}

/* in protected mode: a full collection */
static int
collect_protected(
	lua_State *L
){
	lua_gc(L, LUA_GCCOLLECT, 0);
	return 0;
}

/*
 * protected_call:
 *
 * Calls the function below @nargs arguments under a fresh budget, and
 * turns every way it can fail into a GError: LATTICE_ERROR_PLUGIN for the
 * plugin's own errors, its instruction budget and its memory limit; the
 * host's own code (LATTICE_ERROR_DENIED, ...) when an uncaught host-API
 * error ended it.  On success @nresults values are left on the stack.
 *
 * Nothing here may allocate outside lua_pcall() / lua_cpcall(): a plugin
 * can sit exactly at its memory limit, and Lua ends the process when an
 * allocation fails with no protected call around it.  So the message
 * handler was made with the state and is only fetched.
 */
static gboolean
protected_call(
	LatticeLuaRuntime  *self,
	gint                nargs,
	gint                nresults,
	const gchar        *what,
	GError            **error
){
	lua_State *L;
	gint base;
	gint status;

	L = self->L;
	base = lua_gettop(L) - nargs;
	lua_rawgeti(L, LUA_REGISTRYINDEX, self->traceback);
	lua_insert(L, base);

	self->executed = 0;
	self->over_budget = FALSE;
	self->over_memory = FALSE;
	g_clear_error(&self->host_error);
	self->hook_step = LUA_HOOK_STEP;
	lua_sethook(L, count_hook, LUA_MASKCOUNT, LUA_HOOK_STEP);

	status = lua_pcall(L, nargs, nresults, base);

	lua_sethook(L, NULL, 0, 0);
	lua_remove(L, base);

	if (status == 0 && !self->over_budget && !self->over_memory)
		return TRUE;

	/* failed: pick the reason, most fundamental first */
	if (self->over_memory || status == LUA_ERRMEM)
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: memory limit of %" G_GSIZE_FORMAT
		            " MiB exceeded", what, self->max_memory / (1024 * 1024));
	else if (self->over_budget)
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: instruction limit of %" G_GINT64_FORMAT
		            " exceeded", what, self->max_instructions);
	else if (self->host_error != NULL)
		g_set_error(error, self->host_error->domain, self->host_error->code, "%s: %s", what,
		            self->host_error->message);
	else
	{
		const char *message = lua_tostring(L, -1);

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", what,
		            message != NULL ? message : "(no message)");
	}
	lua_pop(L, status != 0 ? 1 : nresults);
	g_clear_error(&self->host_error);
	/* the collector may allocate too (it resizes its string table) */
	if (lua_cpcall(L, collect_protected, NULL) != 0)
		lua_pop(L, 1);
	return FALSE;
}

/* ── host API ────────────────────────────────────────────────────────── */

/*
 * raise_host_error:
 *
 * Keeps @error (taking ownership) so the call reports the host's own
 * code, and raises it in Lua, where a pcall may catch it.
 */
static int
raise_host_error(
	lua_State         *L,
	LatticeLuaRuntime *self,
	GError            *error
){
	g_clear_error(&self->host_error);
	self->host_error = error;
	lua_pushstring(L, error->message);
	return lua_error(L);
}

static int
api_log(
	lua_State *L
){
	LatticeLuaRuntime *self;
	GString *line;
	gint n;
	gint i;

	self = runtime_from_state(L);
	n = lua_gettop(L);
	line = g_string_new(NULL);
	for (i = 1; i <= n; i++)
	{
		const char *s = lua_tostring(L, i);

		if (i > 1)
			g_string_append_c(line, '\t');
		g_string_append(line, s != NULL ? s : (lua_isnil(L, i) ? "nil" : luaL_typename(L, i)));
		if (line->len > LATTICE_PLUGIN_LOG_MAX)
			break;
	}
	lattice_plugin_host_log(self->plugin, line->str);
	g_string_free(line, TRUE);
	return 0;
}

static int
api_register_command(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *name;
	const char *description;
	GError *error = NULL;

	self = runtime_from_state(L);
	name = luaL_checkstring(L, 1);
	description = luaL_optstring(L, 2, "");
	if (!lattice_plugin_host_register_command(self->plugin, name, description, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_send_message(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *room_id;
	const char *text;
	GError *error = NULL;

	self = runtime_from_state(L);
	room_id = luaL_checkstring(L, 1);
	text = luaL_checkstring(L, 2);
	if (!lattice_plugin_host_send_message(self->plugin, room_id, text, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_notify(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *title;
	const char *body;
	GError *error = NULL;

	self = runtime_from_state(L);
	title = luaL_checkstring(L, 1);
	body = luaL_optstring(L, 2, "");
	if (!lattice_plugin_host_notify(self->plugin, title, body, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_set_timer(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *name;
	lua_Number seconds;
	gboolean repeat;
	GError *error = NULL;

	self = runtime_from_state(L);
	name = luaL_checkstring(L, 1);
	seconds = luaL_checknumber(L, 2);
	repeat = lua_toboolean(L, 3);
	if (!lattice_plugin_host_set_timer(self->plugin, name, (gint64)seconds, repeat, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_cancel_timer(
	lua_State *L
){
	LatticeLuaRuntime *self;

	self = runtime_from_state(L);
	lattice_plugin_host_cancel_timer(self->plugin, luaL_checkstring(L, 1));
	return 0;
}

static int
api_http_get(
	lua_State *L
){
	LatticeLuaRuntime *self;
	gchar *id;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = lattice_plugin_host_http_get(self->plugin, luaL_checkstring(L, 1), &error);
	if (id == NULL)
		return raise_host_error(L, self, error);
	/* copy into Lua first, then free: pushstring may raise on memory */
	lua_pushlstring(L, id, strlen(id));
	g_free(id);
	return 1;
}

static int
push_request_id(
	lua_State *L,
	gchar     *id
){
	/* copy into Lua first, then free: pushstring may raise on memory */
	lua_pushlstring(L, id, strlen(id));
	g_free(id);
	return 1;
}

static int
api_http_post(
	lua_State *L
){
	LatticeLuaRuntime *self;
	gchar *id;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = lattice_plugin_host_http_post(self->plugin, luaL_checkstring(L, 1), luaL_optstring(L, 2, ""),
	                                   luaL_optstring(L, 3, NULL), &error);
	if (id == NULL)
		return raise_host_error(L, self, error);
	return push_request_id(L, id);
}

/* lattice.file_read/list(path), file_write/append(path, text) */
static int
api_file(
	lua_State   *L,
	const gchar *op,
	gboolean     with_text
){
	LatticeLuaRuntime *self;
	gchar *id;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = lattice_plugin_host_file(self->plugin, op, luaL_checkstring(L, 1), with_text ? luaL_checkstring(L, 2) : NULL,
	                              &error);
	if (id == NULL)
		return raise_host_error(L, self, error);
	return push_request_id(L, id);
}

static int
api_file_read(
	lua_State *L
){
	return api_file(L, "read", FALSE);
}

static int
api_file_write(
	lua_State *L
){
	return api_file(L, "write", TRUE);
}

static int
api_file_append(
	lua_State *L
){
	return api_file(L, "append", TRUE);
}

static int
api_file_list(
	lua_State *L
){
	return api_file(L, "list", FALSE);
}

static int
api_storage_get(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *key;
	gchar *value = NULL;
	GError *error = NULL;

	self = runtime_from_state(L);
	key = luaL_checkstring(L, 1);
	if (!lattice_plugin_host_storage_get(self->plugin, key, &value, &error))
		return raise_host_error(L, self, error);
	if (value == NULL)
	{
		lua_pushnil(L);
		return 1;
	}
	/* copy into Lua first, then free: pushstring may raise on memory */
	lua_pushlstring(L, value, strlen(value));
	g_free(value);
	return 1;
}

static int
api_storage_set(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *key;
	const char *value;
	GError *error = NULL;

	self = runtime_from_state(L);
	key = luaL_checkstring(L, 1);
	value = lua_isnoneornil(L, 2) ? NULL : luaL_checkstring(L, 2);
	if (!lattice_plugin_host_storage_set(self->plugin, key, value, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_storage_delete(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *key;
	GError *error = NULL;

	self = runtime_from_state(L);
	key = luaL_checkstring(L, 1);
	if (!lattice_plugin_host_storage_set(self->plugin, key, NULL, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_config_get(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *key;
	gchar *value = NULL;
	GError *error = NULL;

	self = runtime_from_state(L);
	key = luaL_checkstring(L, 1);
	if (!lattice_plugin_host_config_get(self->plugin, key, &value, &error))
		return raise_host_error(L, self, error);
	if (value == NULL)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushlstring(L, value, strlen(value));
	g_free(value);
	return 1;
}

static int
api_setting(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *key;
	gchar *value = NULL;
	GError *error = NULL;

	self = runtime_from_state(L);
	key = luaL_checkstring(L, 1);
	if (!lattice_plugin_host_setting(self->plugin, key, &value, &error))
		return raise_host_error(L, self, error);
	if (value == NULL)
	{
		lua_pushnil(L);
		return 1;
	}
	/* copy into Lua first, then free: pushstring may raise on memory */
	lua_pushlstring(L, value, strlen(value));
	g_free(value);
	return 1;
}

static int
api_veto(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const char *reason;
	GError *error = NULL;

	self = runtime_from_state(L);
	reason = luaL_optstring(L, 1, "");
	if (!lattice_plugin_host_veto(self->plugin, reason, &error))
		return raise_host_error(L, self, error);
	return 0;
}

/* writes to the read-only `lattice` proxy fail */
static int
api_readonly(
	lua_State *L
){
	return luaL_error(L, "the lattice table is read-only");
}

/* ── sandbox ─────────────────────────────────────────────────────────── */

/*
 * sandbox_load:
 *
 * load(chunk [, chunkname]) and loadstring(chunk [, chunkname]) for text
 * only: a string chunk compiled in mode "t" (bytecode is refused), never
 * a reader function.  Returns the function, or nil and a message.
 */
static int
sandbox_load(
	lua_State *L
){
	size_t len;
	const char *chunk;
	const char *name;

	if (lua_type(L, 1) != LUA_TSTRING)
	{
		lua_pushnil(L);
		lua_pushliteral(L, "load: only source text is accepted");
		return 2;
	}
	chunk = lua_tolstring(L, 1, &len);
	name = luaL_optstring(L, 2, "=(load)");
	if (luaL_loadbufferx(L, chunk, len, name, "t") != 0)
	{
		lua_pushnil(L);
		lua_insert(L, -2);
		return 2;
	}
	return 1;
}

/* collectgarbage("count" | "collect" | "step"): no tuning of the collector */
static int
sandbox_collectgarbage(
	lua_State *L
){
	const char *opt;

	opt = luaL_optstring(L, 1, "collect");
	if (strcmp(opt, "count") == 0)
	{
		lua_pushnumber(L, (lua_Number)lua_gc(L, LUA_GCCOUNT, 0) +
		                  (lua_Number)lua_gc(L, LUA_GCCOUNTB, 0) / 1024.0);
		return 1;
	}
	if (strcmp(opt, "collect") == 0)
	{
		lua_gc(L, LUA_GCCOLLECT, 0);
		lua_pushinteger(L, 0);
		return 1;
	}
	if (strcmp(opt, "step") == 0)
	{
		lua_pushboolean(L, lua_gc(L, LUA_GCSTEP, 0));
		return 1;
	}
	return luaL_error(L, "collectgarbage: option \"%s\" is not available to plugins", opt);
}

/*
 * guarded_handler:
 *
 * The message handler xpcall really gets: the plugin's (upvalue 1), but
 * not once the call is over its instruction budget or memory limit.  The
 * count hook raises "instruction limit exceeded" from inside itself, and
 * LuaJIT calls the message handler before it leaves the hook: no count
 * hook fires in it, so a handler that loops would never be stopped.  Any
 * other error reaches the handler with the hooks on.
 */
static int
guarded_handler(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);

	if (self->over_budget || self->over_memory)
	{
		lua_settop(L, 1);   /* the error as it is */
		return 1;
	}
	lua_pushvalue(L, lua_upvalueindex(1));
	lua_insert(L, 1);
	lua_call(L, lua_gettop(L) - 1, 1);
	return 1;
}

/* guard(handler): @handler as guarded_handler() runs it */
static int
sandbox_guard(
	lua_State *L
){
	luaL_argcheck(L, lua_isfunction(L, 1), 2, "function expected (xpcall's message handler)");
	lua_settop(L, 1);
	lua_pushcclosure(L, guarded_handler, 1);
	return 1;
}

/*
 * replace_xpcall:
 *
 * xpcall(f, handler, ...) with the handler guarded.  A Lua function that
 * ends in a tail call of the real xpcall, so a coroutine can still yield
 * across it (a C function in between would forbid that); the real one is
 * reachable through its upvalue only, which nothing in the sandbox reads.
 */
static void
replace_xpcall(
	lua_State *L
){
	static const char source[] =
		"local xpcall, guard = ...\n"
		"return function(f, handler, ...) return xpcall(f, guard(handler), ...) end";

	if (luaL_loadbufferx(L, source, sizeof(source) - 1, "=xpcall", "t") != 0)
		g_error("the xpcall wrapper does not compile: %s", lua_tostring(L, -1));
	lua_getglobal(L, "xpcall");
	lua_pushcfunction(L, sandbox_guard);
	lua_call(L, 2, 1);
	lua_setglobal(L, "xpcall");
}

static void
open_library(
	lua_State     *L,
	const char    *name,
	lua_CFunction  open
){
	lua_pushcfunction(L, open);
	lua_pushstring(L, name);
	lua_call(L, 1, 0);
}

/*
 * open_sandbox:
 *
 * The libraries a plugin has and the functions removed from them.  Runs
 * unprotected right after the state is made, with a small, fixed amount
 * of allocation well below any configurable memory limit.
 */
static void
open_sandbox(
	lua_State *L
){
	static const char * const base_removed[] = {
		"dofile", "loadfile", "load", "loadstring", "getfenv", "setfenv", "gcinfo",
		"require", "module", "collectgarbage",
		/* a userdata with a __gc of the plugin's: its finalizer would run
		 * during a collection outside any budget */
		"newproxy", NULL
	};
	static const char * const os_kept[] = { "time", "clock", "date", NULL };
	guint i;

	open_library(L, "", luaopen_base);
	open_library(L, LUA_TABLIBNAME, luaopen_table);
	open_library(L, LUA_STRLIBNAME, luaopen_string);
	open_library(L, LUA_MATHLIBNAME, luaopen_math);
	open_library(L, LUA_BITLIBNAME, luaopen_bit);
	open_library(L, LUA_OSLIBNAME, luaopen_os);

	/* base: nothing that reads files, swaps environments or loads bytecode */
	for (i = 0; base_removed[i] != NULL; i++)
	{
		lua_pushnil(L);
		lua_setglobal(L, base_removed[i]);
	}
	lua_pushcfunction(L, sandbox_load);
	lua_setglobal(L, "load");
	lua_pushcfunction(L, sandbox_load);
	lua_setglobal(L, "loadstring");
	lua_pushcfunction(L, sandbox_collectgarbage);
	lua_setglobal(L, "collectgarbage");
	replace_xpcall(L);

	/* string.dump produces bytecode: gone */
	lua_getglobal(L, LUA_STRLIBNAME);
	lua_pushnil(L);
	lua_setfield(L, -2, "dump");
	lua_pop(L, 1);

	/* os: the clock only (no execute, exit, getenv, remove, rename, tmpname,
	 * setlocale); the registry's _LOADED.os is replaced too */
	lua_getglobal(L, LUA_OSLIBNAME);
	lua_newtable(L);
	for (i = 0; os_kept[i] != NULL; i++)
	{
		lua_getfield(L, -2, os_kept[i]);
		lua_setfield(L, -2, os_kept[i]);
	}
	lua_remove(L, -2);
	lua_pushvalue(L, -1);
	lua_setglobal(L, LUA_OSLIBNAME);
	lua_getfield(L, LUA_REGISTRYINDEX, "_LOADED");
	if (lua_istable(L, -1))
	{
		lua_pushvalue(L, -2);
		lua_setfield(L, -2, LUA_OSLIBNAME);
	}
	lua_pop(L, 2);
}

static int
api_show(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	const char *title = luaL_checkstring(L, 1);
	const char *text = luaL_checkstring(L, 2);
	GError *error = NULL;

	if (!lattice_plugin_host_show(self->plugin, title, text, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_json_get(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	const char *text = luaL_checkstring(L, 1);
	const char *path = luaL_optstring(L, 2, "");
	gchar *value = NULL;
	GError *error = NULL;

	if (!lattice_plugin_host_json_get(self->plugin, text, path, &value, &error))
		return raise_host_error(L, self, error);
	if (value == NULL)
	{
		lua_pushnil(L);
		return 1;
	}
	lua_pushlstring(L, value, strlen(value));
	g_free(value);
	return 1;
}

static int
api_json_count(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	const char *text = luaL_checkstring(L, 1);
	const char *path = luaL_optstring(L, 2, "");

	lua_pushnumber(L, (lua_Number)lattice_plugin_host_json_count(self->plugin, text, path));
	return 1;
}

static int
api_local_time(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	gchar *now = lattice_plugin_host_local_time(self->plugin);

	lua_pushlstring(L, now, strlen(now));
	g_free(now);
	return 1;
}

static int
api_uri_escape(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	gchar *escaped = lattice_plugin_host_uri_escape(self->plugin, luaL_checkstring(L, 1));

	lua_pushlstring(L, escaped, strlen(escaped));
	g_free(escaped);
	return 1;
}

/* ── JSON in and out (widgets, feeds) ────────────────────────────────── */

/* the deepest table lattice.widget_update() or json_decode() handles */
#define LUA_JSON_DEPTH (16)

/* the largest text lattice.json_decode() reads */
#define LUA_JSON_MAX (256 * 1024)

/* appends @s as a JSON string; FALSE when it is not UTF-8 */
static gboolean
json_string_append(
	GString     *out,
	const gchar *s,
	gsize        len
){
	gsize i;

	if (!g_utf8_validate(s, (gssize)len, NULL))
		return FALSE;
	g_string_append_c(out, '"');
	for (i = 0; i < len; i++)
	{
		guchar c = (guchar)s[i];

		if (c == '"' || c == '\\')
		{
			g_string_append_c(out, '\\');
			g_string_append_c(out, (gchar)c);
		}
		else if (c < 0x20)
			g_string_append_printf(out, "\\u%04x", c);
		else
			g_string_append_c(out, (gchar)c);
	}
	g_string_append_c(out, '"');
	return TRUE;
}

/*
 * lua_to_json:
 *
 * The Lua value at @index as JSON into @out: nil null, booleans, finite
 * numbers (NaN and infinities null), UTF-8 strings, tables as arrays
 * (keys exactly 1..n) or objects (string keys only).  Functions, userdata
 * and threads, a non-string key, nesting past LUA_JSON_DEPTH or output
 * past LATTICE_WIDGET_DATA_JSON_MAX set @problem and return FALSE.
 * Raises nothing (no allocation through Lua).
 */
static gboolean
lua_to_json(
	lua_State    *L,
	int           index,
	guint         depth,
	GString      *out,
	const gchar **problem
){
	if (out->len > LATTICE_WIDGET_DATA_JSON_MAX)
	{
		*problem = "the data is too large";
		return FALSE;
	}
	switch (lua_type(L, index))
	{
	case LUA_TNIL:
		g_string_append(out, "null");
		return TRUE;
	case LUA_TBOOLEAN:
		g_string_append(out, lua_toboolean(L, index) ? "true" : "false");
		return TRUE;
	case LUA_TNUMBER:
	{
		gdouble d = lua_tonumber(L, index);
		gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

		if (!isfinite(d))
			g_string_append(out, "null");
		else if (d == (gdouble)(gint64)d && d > -9007199254740992.0 && d < 9007199254740992.0)
			g_string_append_printf(out, "%" G_GINT64_FORMAT, (gint64)d);
		else
			g_string_append(out, g_ascii_dtostr(buffer, sizeof(buffer), d));
		return TRUE;
	}
	case LUA_TSTRING:
	{
		size_t len;
		const char *str = lua_tolstring(L, index, &len);

		if (!json_string_append(out, str, len))
		{
			*problem = "a string is not UTF-8";
			return FALSE;
		}
		return TRUE;
	}
	case LUA_TTABLE:
	{
		size_t n;
		guint count = 0;
		gboolean array = TRUE;
		gboolean first = TRUE;

		if (depth >= LUA_JSON_DEPTH || !lua_checkstack(L, 4))
		{
			*problem = "the data is nested too deep";
			return FALSE;
		}
		if (index < 0)
			index = lua_gettop(L) + index + 1;
		/* an array when the keys are exactly 1..n */
		n = lua_objlen(L, index);
		lua_pushnil(L);
		while (lua_next(L, index) != 0)
		{
			count++;
			if (lua_type(L, -2) != LUA_TNUMBER)
				array = FALSE;
			lua_pop(L, 1);
		}
		array = array && count == n;
		if (array)
		{
			size_t i;

			g_string_append_c(out, '[');
			for (i = 1; i <= n; i++)
			{
				gboolean ok;

				if (i > 1)
					g_string_append_c(out, ',');
				lua_rawgeti(L, index, (int)i);
				ok = lua_to_json(L, -1, depth + 1, out, problem);
				lua_pop(L, 1);
				if (!ok)
					return FALSE;
			}
			g_string_append_c(out, ']');
			return TRUE;
		}
		g_string_append_c(out, '{');
		lua_pushnil(L);
		while (lua_next(L, index) != 0)
		{
			size_t len;
			const char *key;

			if (lua_type(L, -2) != LUA_TSTRING)
			{
				lua_pop(L, 2);
				*problem = "a table key must be a string (or the table a list)";
				return FALSE;
			}
			key = lua_tolstring(L, -2, &len);
			if (!first)
				g_string_append_c(out, ',');
			first = FALSE;
			if (!json_string_append(out, key, len))
			{
				lua_pop(L, 2);
				*problem = "a key is not UTF-8";
				return FALSE;
			}
			g_string_append_c(out, ':');
			if (!lua_to_json(L, -1, depth + 1, out, problem))
			{
				lua_pop(L, 2);
				return FALSE;
			}
			lua_pop(L, 1);
		}
		g_string_append_c(out, '}');
		return TRUE;
	}
	default:
		*problem = "functions, userdata and threads cannot be sent";
		return FALSE;
	}
}

/* a JSON node as a Lua value (null and anything past the depth: nil) */
static void
push_json_node(
	lua_State *L,
	JsonNode  *node,
	guint      depth
){
	if (node == NULL || depth > LUA_JSON_DEPTH || !lua_checkstack(L, 4) || JSON_NODE_HOLDS_NULL(node))
	{
		lua_pushnil(L);
		return;
	}
	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *object = json_node_get_object(node);
		GList *members = json_object_get_members(object);
		GList *l;

		lua_createtable(L, 0, (int)MIN(g_list_length(members), 1024));
		for (l = members; l != NULL; l = l->next)
		{
			lua_pushstring(L, l->data);
			push_json_node(L, json_object_get_member(object, l->data), depth + 1);
			lua_settable(L, -3);
		}
		g_list_free(members);
		return;
	}
	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *array = json_node_get_array(node);
		guint n = json_array_get_length(array);
		guint i;

		lua_createtable(L, (int)MIN(n, 1024), 0);
		for (i = 0; i < n; i++)
		{
			push_json_node(L, json_array_get_element(array, i), depth + 1);
			lua_rawseti(L, -2, (int)(i + 1));
		}
		return;
	}
	switch (json_node_get_value_type(node))
	{
	case G_TYPE_STRING:
		lua_pushstring(L, json_node_get_string(node));
		return;
	case G_TYPE_INT64:
		lua_pushnumber(L, (lua_Number)json_node_get_int(node));
		return;
	case G_TYPE_DOUBLE:
		lua_pushnumber(L, json_node_get_double(node));
		return;
	case G_TYPE_BOOLEAN:
		lua_pushboolean(L, json_node_get_boolean(node));
		return;
	default:
		lua_pushnil(L);
		return;
	}
}

typedef struct
{
	JsonNode *root;
} DecodeCall;

/* in protected mode: the decoded value into the registry */
static int
push_decoded(
	lua_State *L
){
	DecodeCall *call = lua_touserdata(L, 1);

	push_json_node(L, call->root, 0);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.decoded");
	return 0;
}

/*
 * push_json_text:
 *
 * @json (lattice's own output, or a plugin's text) decoded and pushed.
 * Pushing allocates through Lua and may raise: it runs protected, so the
 * parser is always freed before any error goes on.  Returns FALSE (nothing
 * pushed) when @json is not JSON.
 */
static gboolean
push_json_text(
	lua_State   *L,
	const gchar *json
){
	JsonParser *parser = json_parser_new();
	DecodeCall call = { NULL };
	int status;

	if (!json_parser_load_from_data(parser, json, -1, NULL) || json_parser_get_root(parser) == NULL)
	{
		g_object_unref(parser);
		return FALSE;
	}
	call.root = json_parser_get_root(parser);
	status = lua_cpcall(L, push_decoded, &call);
	g_object_unref(parser);
	if (status != 0)
		lua_error(L);  /* the error object is on the stack */
	lua_getfield(L, LUA_REGISTRYINDEX, "lattice.decoded");
	lua_pushnil(L);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.decoded");
	return TRUE;
}

/* whether @json nests at most LUA_JSON_DEPTH deep (outside strings) */
static gboolean
json_shallow(
	const gchar *json
){
	gboolean in_string = FALSE;
	gboolean escaped = FALSE;
	guint depth = 0;
	const gchar *p;

	for (p = json; *p != '\0'; p++)
	{
		if (in_string)
		{
			if (escaped)
				escaped = FALSE;
			else if (*p == '\\')
				escaped = TRUE;
			else if (*p == '"')
				in_string = FALSE;
			continue;
		}
		if (*p == '"')
			in_string = TRUE;
		else if ((*p == '[' || *p == '{') && ++depth > LUA_JSON_DEPTH)
			return FALSE;
		else if ((*p == ']' || *p == '}') && depth > 0)
			depth--;
	}
	return TRUE;
}

/* lattice.json_decode(text): a table (or a value), or nil and a reason */
static int
api_json_decode(
	lua_State *L
){
	size_t len;
	const char *text = luaL_checklstring(L, 1, &len);

	if (len > LUA_JSON_MAX || !g_utf8_validate(text, (gssize)len, NULL) || memchr(text, '\0', len) != NULL ||
	    !json_shallow(text))
	{
		lua_pushnil(L);
		lua_pushstring(L, "not JSON text this can read (UTF-8, at most 256 KiB, nested at most 16 deep)");
		return 2;
	}
	if (!push_json_text(L, text))
	{
		lua_pushnil(L);
		lua_pushstring(L, "not JSON");
		return 2;
	}
	return 1;
}

/* lattice.feed_parse(text): {title, truncated, items = {...}}, or nil and a reason */
static int
api_feed_parse(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	GError *error = NULL;
	gchar *json;

	json = lattice_plugin_host_feed_parse(self->plugin, luaL_checkstring(L, 1), &error);
	if (json == NULL)
	{
		lua_pushnil(L);
		lua_pushstring(L, error->message);
		g_error_free(error);
		return 2;
	}
	if (!push_json_text(L, json))
	{
		g_free(json);
		lua_pushnil(L);
		lua_pushstring(L, "the feed could not be read");
		return 2;
	}
	g_free(json);
	return 1;
}

/* lattice.widget_update(instance, data): data a table (sent as JSON) or JSON text */
static int
api_widget_update(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);
	const gchar *problem = NULL;
	const char *instance = luaL_checkstring(L, 1);
	GError *error = NULL;
	GString *json;
	gboolean ok;

	if (lua_type(L, 2) == LUA_TSTRING)
		json = g_string_new(lua_tostring(L, 2));
	else
	{
		luaL_checktype(L, 2, LUA_TTABLE);
		json = g_string_new(NULL);
		if (!lua_to_json(L, 2, 0, json, &problem))
		{
			g_string_free(json, TRUE);
			return luaL_error(L, "lattice.widget_update: %s", problem);
		}
	}
	ok = lattice_plugin_host_widget_update(self->plugin, instance, json->str, &error);
	g_string_free(json, TRUE);
	if (!ok)
		return raise_host_error(L, self, error);
	return 0;
}

/*
 * open_api:
 *
 * `lattice`, a read-only proxy over the host functions, and print() as
 * lattice.log().
 */
/*
 * The media pickers' functions.  Arguments are read (luaL_check*, which
 * may raise) before anything is allocated, and the host's result freed
 * before an error is raised: nothing g_auto* lives across a lua_error.
 */
static int
api_media_picker_open(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *title;
	gchar *id;
	GError *error = NULL;

	self = runtime_from_state(L);
	title = luaL_checkstring(L, 1);
	id = lattice_plugin_host_media_picker_open(self->plugin, title, &error);
	if (id == NULL)
		return raise_host_error(L, self, error);
	return push_request_id(L, id);
}

static int
api_media_picker_group(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *id;
	const gchar *group;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = luaL_checkstring(L, 1);
	group = luaL_checkstring(L, 2);
	if (!lattice_plugin_host_media_picker_group(self->plugin, id, group, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_media_picker_add(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *id;
	const gchar *group;
	const gchar *title;
	const gchar *preview;
	const gchar *url;
	lua_Integer width;
	lua_Integer height;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = luaL_checkstring(L, 1);
	group = luaL_checkstring(L, 2);
	title = luaL_checkstring(L, 3);
	preview = luaL_checkstring(L, 4);
	url = luaL_checkstring(L, 5);
	width = luaL_optinteger(L, 6, 0);
	height = luaL_optinteger(L, 7, 0);
	if (!lattice_plugin_host_media_picker_add(self->plugin, id, group, title, preview, url, (gint64)width,
	                                          (gint64)height, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_media_picker_done(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *id;
	const gchar *group;
	const gchar *status;
	const gchar *next;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = luaL_checkstring(L, 1);
	group = luaL_checkstring(L, 2);
	status = luaL_optstring(L, 3, "");
	next = luaL_optstring(L, 4, "");
	if (!lattice_plugin_host_media_picker_done(self->plugin, id, group, status, next, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_media_picker_is_open(
	lua_State *L
){
	LatticeLuaRuntime *self = runtime_from_state(L);

	lua_pushboolean(L, lattice_plugin_host_media_picker_is_open(self->plugin, luaL_checkstring(L, 1)));
	return 1;
}

static int
api_choice_add(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *text[8];
	GError *error = NULL;
	gint i;

	/* id, group, token and title; note, description, poster and actions may be left out */
	self = runtime_from_state(L);
	for (i = 0; i < 8; i++)
		text[i] = i < 4 ? luaL_checkstring(L, i + 1) : luaL_optstring(L, i + 1, "");
	if (!lattice_plugin_host_choice_add(self->plugin, text[0], text[1], text[2], text[3], text[4], text[5], text[6],
	                                    text[7], &error))
		return raise_host_error(L, self, error);
	return 0;
}

static int
api_choice_update(
	lua_State *L
){
	LatticeLuaRuntime *self;
	const gchar *id;
	const gchar *token;
	const gchar *note;
	const gchar *actions;
	GError *error = NULL;

	self = runtime_from_state(L);
	id = luaL_checkstring(L, 1);
	token = luaL_checkstring(L, 2);
	note = luaL_optstring(L, 3, "");
	actions = luaL_optstring(L, 4, "");
	if (!lattice_plugin_host_choice_update(self->plugin, id, token, note, actions, &error))
		return raise_host_error(L, self, error);
	return 0;
}

static void
open_api(
	lua_State *L
){
	static const luaL_Reg functions[] = {
		{ "log", api_log },
		{ "register_command", api_register_command },
		{ "send_message", api_send_message },
		{ "notify", api_notify },
		{ "storage_get", api_storage_get },
		{ "storage_set", api_storage_set },
		{ "storage_delete", api_storage_delete },
		{ "config_get", api_config_get },
		{ "setting", api_setting },
		{ "veto", api_veto },
		{ "set_timer", api_set_timer },
		{ "cancel_timer", api_cancel_timer },
		{ "http_get", api_http_get },
		{ "http_post", api_http_post },
		{ "file_read", api_file_read },
		{ "file_write", api_file_write },
		{ "file_append", api_file_append },
		{ "file_list", api_file_list },
		{ "show", api_show },
		{ "json_get", api_json_get },
		{ "json_count", api_json_count },
		{ "uri_escape", api_uri_escape },
		{ "local_time", api_local_time },
		{ "widget_update", api_widget_update },
		{ "json_decode", api_json_decode },
		{ "feed_parse", api_feed_parse },
		{ "media_picker_open", api_media_picker_open },
		{ "media_picker_group", api_media_picker_group },
		{ "media_picker_add", api_media_picker_add },
		{ "media_picker_done", api_media_picker_done },
		{ "media_picker_is_open", api_media_picker_is_open },
		{ "choice_add", api_choice_add },
		{ "choice_update", api_choice_update },
		{ NULL, NULL }
	};
	guint i;

	lua_newtable(L);                 /* the proxy */
	lua_newtable(L);                 /* its metatable */
	lua_newtable(L);                 /* the functions */
	for (i = 0; functions[i].name != NULL; i++)
	{
		lua_pushcfunction(L, functions[i].func);
		lua_setfield(L, -2, functions[i].name);
	}
	lua_setfield(L, -2, "__index");
	lua_pushcfunction(L, api_readonly);
	lua_setfield(L, -2, "__newindex");
	lua_pushboolean(L, 0);
	lua_setfield(L, -2, "__metatable");
	lua_setmetatable(L, -2);
	lua_setglobal(L, "lattice");

	lua_pushcfunction(L, api_log);
	lua_setglobal(L, "print");
}

/* ── payloads ────────────────────────────────────────────────────────── */

/*
 * push_variant:
 *
 * A GVariant as a Lua value: scalars as numbers, booleans and strings,
 * dictionaries as keyed tables, arrays and tuples as 1-based tables,
 * maybes as nil or their value.  Deeper than LUA_PAYLOAD_DEPTH is nil.
 */
static void
push_variant(
	lua_State *L,
	GVariant  *value,
	guint      depth
){
	const GVariantType *type;

	if (value == NULL || depth > LUA_PAYLOAD_DEPTH || !lua_checkstack(L, 4))
	{
		lua_pushnil(L);
		return;
	}
	type = g_variant_get_type(value);
	switch (g_variant_classify(value))
	{
	case G_VARIANT_CLASS_BOOLEAN:
		lua_pushboolean(L, g_variant_get_boolean(value));
		return;
	case G_VARIANT_CLASS_BYTE:
		lua_pushnumber(L, g_variant_get_byte(value));
		return;
	case G_VARIANT_CLASS_INT16:
		lua_pushnumber(L, g_variant_get_int16(value));
		return;
	case G_VARIANT_CLASS_UINT16:
		lua_pushnumber(L, g_variant_get_uint16(value));
		return;
	case G_VARIANT_CLASS_INT32:
		lua_pushnumber(L, g_variant_get_int32(value));
		return;
	case G_VARIANT_CLASS_UINT32:
		lua_pushnumber(L, g_variant_get_uint32(value));
		return;
	case G_VARIANT_CLASS_INT64:
		lua_pushnumber(L, (lua_Number)g_variant_get_int64(value));
		return;
	case G_VARIANT_CLASS_UINT64:
		lua_pushnumber(L, (lua_Number)g_variant_get_uint64(value));
		return;
	case G_VARIANT_CLASS_DOUBLE:
		lua_pushnumber(L, g_variant_get_double(value));
		return;
	case G_VARIANT_CLASS_STRING:
	case G_VARIANT_CLASS_OBJECT_PATH:
	case G_VARIANT_CLASS_SIGNATURE:
	{
		gsize len;
		const gchar *s = g_variant_get_string(value, &len);

		lua_pushlstring(L, s, len);
		return;
	}
	case G_VARIANT_CLASS_VARIANT:
	{
		GVariant *inner = g_variant_get_variant(value);

		push_variant(L, inner, depth + 1);
		g_variant_unref(inner);
		return;
	}
	case G_VARIANT_CLASS_MAYBE:
	{
		GVariant *inner = g_variant_get_maybe(value);

		push_variant(L, inner, depth + 1);
		if (inner != NULL)
			g_variant_unref(inner);
		return;
	}
	case G_VARIANT_CLASS_ARRAY:
	case G_VARIANT_CLASS_TUPLE:
	{
		gsize n = g_variant_n_children(value);
		gboolean dict = g_variant_type_is_array(type) &&
		                g_variant_type_is_dict_entry(g_variant_type_element(type));
		gsize i;

		lua_createtable(L, dict ? 0 : (gint)MIN(n, 1024), dict ? (gint)MIN(n, 1024) : 0);
		for (i = 0; i < n; i++)
		{
			GVariant *child = g_variant_get_child_value(value, i);

			if (dict)
			{
				GVariant *key = g_variant_get_child_value(child, 0);
				GVariant *val = g_variant_get_child_value(child, 1);

				push_variant(L, key, depth + 1);
				push_variant(L, val, depth + 1);
				if (lua_isnil(L, -2))
					lua_pop(L, 2);
				else
					lua_settable(L, -3);
				g_variant_unref(key);
				g_variant_unref(val);
			}
			else
			{
				push_variant(L, child, depth + 1);
				lua_rawseti(L, -2, (gint)(i + 1));
			}
			g_variant_unref(child);
		}
		return;
	}
	case G_VARIANT_CLASS_HANDLE:
	case G_VARIANT_CLASS_DICT_ENTRY:
	default:
		lua_pushnil(L);
		return;
	}
}

/*
 * result_from_stack:
 *
 * The hook's return value: a string is `text` (replacement or command
 * output), false is a veto, anything else is no result.
 */
static GVariant *
result_from_stack(
	lua_State *L
){
	GVariantDict dict;

	if (lua_type(L, -1) == LUA_TSTRING)
	{
		size_t len;
		const char *s = lua_tolstring(L, -1, &len);

		if (!g_utf8_validate(s, (gssize)len, NULL) || memchr(s, '\0', len) != NULL)
			return NULL;
		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert_value(&dict, "text", g_variant_new_string(s));
		return g_variant_ref_sink(g_variant_dict_end(&dict));
	}
	if (lua_type(L, -1) == LUA_TBOOLEAN && !lua_toboolean(L, -1))
	{
		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert_value(&dict, "veto", g_variant_new_boolean(TRUE));
		return g_variant_ref_sink(g_variant_dict_end(&dict));
	}
	return NULL;
}

/* ── runtime vfuncs ──────────────────────────────────────────────────── */

static void
lua_runtime_unload(
	LatticePluginRuntime *runtime
){
	LatticeLuaRuntime *self;

	self = LATTICE_LUA_RUNTIME(runtime);
	if (self->L != NULL)
		lua_close(self->L);
	self->L = NULL;
	self->used = 0;
	g_clear_error(&self->host_error);
	self->plugin = NULL;
	self->prepared = FALSE;
}

typedef struct
{
	GVariant *payload;
} PayloadCall;

/* in protected mode: the payload into the registry */
static int
push_payload_protected(
	lua_State *L
){
	PayloadCall *call = lua_touserdata(L, 1);

	push_variant(L, call->payload, 0);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.payload");
	return 0;
}

/*
 * push_payload:
 *
 * @payload converted and pushed.  Converting allocates and may hit the
 * plugin's memory limit: done protected (an error with no protected call
 * around it would end the whole process), then taken from the registry.
 * Returns FALSE (nothing pushed) when it failed.
 */
static gboolean
push_payload(
	lua_State *L,
	GVariant  *payload
){
	PayloadCall call = { payload };

	if (lua_cpcall(L, push_payload_protected, &call) != 0)
	{
		lua_pop(L, 1);   /* the error object */
		return FALSE;
	}
	lua_getfield(L, LUA_REGISTRYINDEX, "lattice.payload");
	lua_pushnil(L);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.payload");
	return TRUE;
}

/* the global function @name, pushed, or FALSE (nothing pushed) */
/* in protected mode: the raw global @name into the registry */
static int
lookup_global_protected(
	lua_State *L
){
	const gchar *name = lua_touserdata(L, 1);

	lua_pushstring(L, name);
	lua_rawget(L, LUA_GLOBALSINDEX);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.global");
	return 0;
}

static gboolean
push_global_function(
	lua_State   *L,
	const gchar *name
){
	/* raw: a plugin's __index on _G must not run here, outside the
	 * protected call and its instruction budget; and protected, since
	 * even the name's string may meet the memory limit */
	if (lua_cpcall(L, lookup_global_protected, (void *)name) != 0)
	{
		lua_pop(L, 1);
		return FALSE;
	}
	lua_getfield(L, LUA_REGISTRYINDEX, "lattice.global");
	lua_pushnil(L);
	lua_setfield(L, LUA_REGISTRYINDEX, "lattice.global");
	if (lua_isfunction(L, -1))
		return TRUE;
	lua_pop(L, 1);
	return FALSE;
}

/*
 * lua_runtime_prepare:
 *
 * Reads the entry (size-capped, text only) and compiles it into a fresh
 * sandboxed state, leaving the chunk on the stack unrun.  No plugin code
 * runs and no host function is called: safe on a worker thread.
 */
static gboolean
lua_runtime_prepare(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticeLuaRuntime *self;
	g_autofree gchar *source = NULL;
	g_autofree gchar *chunkname = NULL;
	g_autoptr(GError) local = NULL;
	gsize len;

	self = LATTICE_LUA_RUNTIME(runtime);
	lua_runtime_unload(runtime);
	self->plugin = plugin;

	/* the entry, size-capped, as text */
	if (!g_file_get_contents(lattice_plugin_get_entry_path(plugin), &source, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", lattice_plugin_get_id(plugin),
		            local->message);
		return FALSE;
	}
	if (len > LATTICE_PLUGIN_ENTRY_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: entry script is too large",
		            lattice_plugin_get_id(plugin));
		return FALSE;
	}

	/* a fresh state on our allocator, JIT off, sandbox and API installed */
	self->L = lua_newstate(lua_alloc, self);
	if (self->L == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: cannot create a Lua state",
		            lattice_plugin_get_id(plugin));
		return FALSE;
	}
	luaJIT_setmode(self->L, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
	open_sandbox(self->L);
	open_api(self->L);
	lua_pushcfunction(self->L, traceback_handler);
	self->traceback = luaL_ref(self->L, LUA_REGISTRYINDEX);

	/* compile as text only; the chunk runs in load (the registration) */
	chunkname = g_strdup_printf("=%s", lattice_plugin_get_id(plugin));
	if (luaL_loadbufferx(self->L, source, len, chunkname, "t") != 0)
	{
		const char *message = lua_tostring(self->L, -1);

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", lattice_plugin_get_id(plugin),
		            message != NULL ? message : "cannot compile");
		lua_runtime_unload(runtime);
		return FALSE;
	}
	self->prepared = TRUE;
	return TRUE;
}

static gboolean
lua_runtime_load(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticeLuaRuntime *self;
	guint hook;

	self = LATTICE_LUA_RUNTIME(runtime);
	if ((!self->prepared || self->plugin != plugin) && !lua_runtime_prepare(runtime, plugin, error))
		return FALSE;
	self->prepared = FALSE;

	/* run the chunk: the registration phase */
	if (!protected_call(self, 0, 0, lattice_plugin_get_id(plugin), error))
	{
		lua_runtime_unload(runtime);
		return FALSE;
	}
	if (push_global_function(self->L, "plugin_register") &&
	    !protected_call(self, 0, 0, "plugin_register()", error))
	{
		lua_runtime_unload(runtime);
		return FALSE;
	}

	/* every declared hook needs its function, checked now, not at the first event */
	for (hook = LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED; hook <= LATTICE_PLUGIN_HOOK_LAST; hook++)
	{
		const gchar *function = lattice_plugin_hook_get_function((LatticePluginHook)hook);

		if (!lattice_plugin_has_hook(plugin, (LatticePluginHook)hook))
			continue;
		if (!push_global_function(self->L, function))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "%s: declares the %s hook but defines no %s()", lattice_plugin_get_id(plugin),
			            lattice_plugin_hook_to_string((LatticePluginHook)hook), function);
			lua_runtime_unload(runtime);
			return FALSE;
		}
		lua_pop(self->L, 1);
	}
	return TRUE;
}

static gboolean
lua_runtime_call_hook(
	LatticePluginRuntime  *runtime,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	GError               **error
){
	LatticeLuaRuntime *self;
	const gchar *function;

	self = LATTICE_LUA_RUNTIME(runtime);
	if (self->L == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "the plugin is not loaded");
		return FALSE;
	}
	function = lattice_plugin_hook_get_function(hook);
	if (!push_global_function(self->L, function))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: no %s()",
		            lattice_plugin_get_id(self->plugin), function);
		return FALSE;
	}
	if (!lua_checkstack(self->L, LUA_PAYLOAD_DEPTH * 4))
	{
		lua_pop(self->L, 1);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: out of stack",
		            lattice_plugin_get_id(self->plugin));
		return FALSE;
	}
	if (!push_payload(self->L, payload))
	{
		lua_pop(self->L, 1);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: memory limit of %" G_GSIZE_FORMAT
		            " MiB exceeded passing the event", lattice_plugin_get_id(self->plugin),
		            self->max_memory / (1024 * 1024));
		return FALSE;
	}
	if (!protected_call(self, 1, 1, function, error))
		return FALSE;
	if (result != NULL)
		*result = result_from_stack(self->L);
	lua_pop(self->L, 1);
	return TRUE;
}

#else /* !LATTICE_HAVE_LUA */

static gboolean
lua_runtime_load(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	(void)runtime;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	            "%s: this build of lattice has no Lua runtime (LUA=0)", lattice_plugin_get_id(plugin));
	return FALSE;
}

static gboolean
lua_runtime_call_hook(
	LatticePluginRuntime  *runtime,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	GError               **error
){
	(void)runtime;
	(void)hook;
	(void)payload;
	(void)result;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	            "this build of lattice has no Lua runtime (LUA=0)");
	return FALSE;
}

static void
lua_runtime_unload(
	LatticePluginRuntime *runtime
){
	LATTICE_LUA_RUNTIME(runtime)->plugin = NULL;
}

#endif /* LATTICE_HAVE_LUA */

static void
lattice_lua_runtime_iface_init(
	LatticePluginRuntimeInterface *iface
){
#ifdef LATTICE_HAVE_LUA
	iface->prepare = lua_runtime_prepare;
#endif
	iface->load = lua_runtime_load;
	iface->call_hook = lua_runtime_call_hook;
	iface->unload = lua_runtime_unload;
}

static void
lattice_lua_runtime_finalize(
	GObject *object
){
	lua_runtime_unload(LATTICE_PLUGIN_RUNTIME(object));
	G_OBJECT_CLASS(lattice_lua_runtime_parent_class)->finalize(object);
}

static void
lattice_lua_runtime_class_init(
	LatticeLuaRuntimeClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_lua_runtime_finalize;
}

static void
lattice_lua_runtime_init(
	LatticeLuaRuntime *self
){
	self->max_instructions = 10000000;
	self->max_memory = 64 * 1024 * 1024;
}

/**
 * lattice_lua_runtime_new:
 * @max_instructions: instruction budget per call (at least 1000)
 * @max_memory_bytes: memory limit of the plugin's whole Lua state, in
 *   bytes (at least 1 MiB)
 *
 * A runtime for one Lua plugin.  Usually made by
 * lattice_plugin_runtime_new_for_name() from `plugins.lua_max_*`.
 *
 * Returns: (transfer full): a new #LatticeLuaRuntime
 */
LatticeLuaRuntime *
lattice_lua_runtime_new(
	gint64 max_instructions,
	gint64 max_memory_bytes
){
	LatticeLuaRuntime *self;

	self = g_object_new(LATTICE_TYPE_LUA_RUNTIME, NULL);
	self->max_instructions = MAX(max_instructions, 1000);
	self->max_memory = (gsize)MAX(max_memory_bytes, 1024 * 1024);
	return self;
}
