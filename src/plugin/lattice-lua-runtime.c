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
 *   swallows the error gets another one at once.
 * - A custom allocator enforces plugins.lua_max_memory_mb for the whole
 *   state: an allocation past the limit fails (LUA_ERRMEM), and a call
 *   that hit the limit fails even if the plugin caught the error.
 * - Every call goes through lua_pcall with a traceback handler; nothing a
 *   plugin does unwinds into lattice.
 * - `lattice` is a read-only proxy table; print() goes to lattice.log().
 *
 * C functions called from Lua never hold g_auto* resources across a Lua
 * error (lua_error unwinds with longjmp and skips cleanup attributes):
 * they compute, free, then raise.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"

#include <stdlib.h>
#include <string.h>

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

/*
 * protected_call:
 *
 * Calls the function below @nargs arguments under a fresh budget, and
 * turns every way it can fail into a GError: LATTICE_ERROR_PLUGIN for the
 * plugin's own errors, its instruction budget and its memory limit; the
 * host's own code (LATTICE_ERROR_DENIED, ...) when an uncaught host-API
 * error ended it.  On success @nresults values are left on the stack.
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
	lua_pushcfunction(L, traceback_handler);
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
	lua_gc(L, LUA_GCCOLLECT, 0);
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
		"require", "module", "collectgarbage", NULL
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

/*
 * open_api:
 *
 * `lattice`, a read-only proxy over the host functions, and print() as
 * lattice.log().
 */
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

/* the global function @name, pushed, or FALSE (nothing pushed) */
static gboolean
push_global_function(
	lua_State   *L,
	const gchar *name
){
	lua_getglobal(L, name);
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
	push_variant(self->L, payload, 0);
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
