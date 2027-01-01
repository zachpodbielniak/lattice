/* lattice-suet-runtime.c - sandboxed Tallow plugins on the suet VM
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * One TallowSuet per plugin, from deps/tallow's libtallow-suet:
 *
 * - `sandbox` on and no Tallow capability granted (no fs, net, exec, env,
 *   ffi or gui): file, network, process and environment requests are
 *   refused by suet itself (TALLOW_SUET_ERROR_DENIED);
 * - `restrict-gir` on with an empty allowlist: no GIR call at all;
 * - a step budget per call (plugins.tallow_max_steps), a heap limit
 *   (plugins.tallow_max_memory_mb) and a call-depth limit;
 * - the `lattice` host module (src/plugin/lattice-tallow-host.tlw,
 *   embedded) whose extern fns are bound to the C functions below, each a
 *   thin edge over the shared host API (lattice-plugin-host.c) that checks
 *   the plugin's lattice grants.
 *
 * Loading a Tallow program runs nothing; the plugin must export
 * `fn plugin_register()`, which is called once with registration allowed.
 * Hooks are `fn on_<hook>(ev: Event) -> own ?str`.  A panic, a limit or a
 * denied request comes back from suet as a GError and never aborts the
 * process; a host error keeps its LATTICE_ERROR domain and code.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"

#include <string.h>

#ifdef LATTICE_HAVE_SUET
#include <tallow-suet.h>
#endif

/* the `lattice` host module, embedded by the Makefile */
#include "lattice-tallow-host.h"

/* nested calls a plugin may make before suet stops it */
#define SUET_MAX_DEPTH (1000)

/* the fields of the host module's Event, in its order */
static const gchar * const event_fields[] = {
	"hook", "room_id", "sender", "event_id", "body", "command", "args", "name", NULL
};

/**
 * LatticeSuetRuntime:
 *
 * A #LatticePluginRuntime running one Tallow plugin on suet, sandboxed.
 */
struct _LatticeSuetRuntime
{
	GObject        parent_instance;

	gint64         max_steps;
	gint64         max_memory;
	LatticePlugin *plugin; /* borrowed: the plugin owns its runtime */
#ifdef LATTICE_HAVE_SUET
	TallowSuet    *vm;
	gboolean       prepared; /* compiled and checked, plugin_register not run */
#endif
};

static void lattice_suet_runtime_iface_init(LatticePluginRuntimeInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeSuetRuntime, lattice_suet_runtime, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_PLUGIN_RUNTIME,
                                                    lattice_suet_runtime_iface_init))

/**
 * lattice_suet_runtime_get_host_module_source:
 *
 * The Tallow source of the `lattice` module every Tallow plugin imports:
 * the `Event` struct and the host functions' `extern fn` declarations.
 *
 * Returns: (transfer none): the module's source
 */
const gchar *
lattice_suet_runtime_get_host_module_source(void)
{
	return lattice_tallow_host_source;
}

#ifdef LATTICE_HAVE_SUET

/* ── host functions ──────────────────────────────────────────────────── */

/*
 * arg_string:
 *
 * The @i-th argument as a string ("" for a NULL string).  suet marshals
 * `str` as G_TYPE_STRING; anything else is a host-module bug.
 */
static const gchar *
arg_string(
	const GValue *args,
	guint         n_args,
	guint         i
){
	const gchar *s;

	if (i >= n_args || !G_VALUE_HOLDS_STRING(&args[i]))
		return "";
	s = g_value_get_string(&args[i]);
	return s != NULL ? s : "";
}

/* `?str` results: set when @value is not NULL (taken), unset for none */
static void
set_optional_string(
	GValue *result,
	gchar  *value
){
	if (value == NULL)
		return;
	g_value_init(result, G_TYPE_STRING);
	g_value_take_string(result, value);
}

static gboolean
host_log(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	(void)error;
	lattice_plugin_host_log(self->plugin, arg_string(args, n_args, 0));
	return TRUE;
}

static gboolean
host_register_command(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_register_command(self->plugin, arg_string(args, n_args, 0),
	                                            arg_string(args, n_args, 1), error);
}

static gboolean
host_send_message(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_send_message(self->plugin, arg_string(args, n_args, 0),
	                                        arg_string(args, n_args, 1), error);
}

static gboolean
host_notify(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_notify(self->plugin, arg_string(args, n_args, 0),
	                                  arg_string(args, n_args, 1), error);
}

static gboolean
host_storage_get(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *value = NULL;

	(void)vm;
	if (!lattice_plugin_host_storage_get(self->plugin, arg_string(args, n_args, 0), &value, error))
		return FALSE;
	set_optional_string(result, value);
	return TRUE;
}

static gboolean
host_storage_set(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_storage_set(self->plugin, arg_string(args, n_args, 0),
	                                       arg_string(args, n_args, 1), error);
}

static gboolean
host_storage_delete(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_storage_set(self->plugin, arg_string(args, n_args, 0), NULL, error);
}

static gboolean
host_setting(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *value = NULL;

	(void)vm;
	if (!lattice_plugin_host_setting(self->plugin, arg_string(args, n_args, 0), &value, error))
		return FALSE;
	set_optional_string(result, value);
	return TRUE;
}

static gboolean
host_config_get(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *value = NULL;

	(void)vm;
	if (!lattice_plugin_host_config_get(self->plugin, arg_string(args, n_args, 0), &value, error))
		return FALSE;
	set_optional_string(result, value);
	return TRUE;
}

static gboolean
host_veto(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_veto(self->plugin, arg_string(args, n_args, 0), error);
}

static gboolean
host_set_timer(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gint64 seconds = (n_args > 1 && G_VALUE_HOLDS_INT64(&args[1])) ? g_value_get_int64(&args[1]) : 0;
	gboolean repeat = (n_args > 2 && G_VALUE_HOLDS_BOOLEAN(&args[2])) ? g_value_get_boolean(&args[2]) : FALSE;

	(void)vm;
	(void)result;
	return lattice_plugin_host_set_timer(self->plugin, arg_string(args, n_args, 0), seconds, repeat, error);
}

static gboolean
host_cancel_timer(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	lattice_plugin_host_cancel_timer(self->plugin, arg_string(args, n_args, 0));
	return TRUE;
}

static gboolean
host_http_get(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *id;

	(void)vm;
	id = lattice_plugin_host_http_get(self->plugin, arg_string(args, n_args, 0), error);
	if (id == NULL)
		return FALSE;
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_STRING);
		g_value_take_string(result, id);
	}
	else
		g_free(id);
	return TRUE;
}

/* A request id as the call's result. */
static gboolean
return_id(
	gchar   *id,
	GValue  *result
){
	if (id == NULL)
		return FALSE;
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_STRING);
		g_value_take_string(result, id);
	}
	else
		g_free(id);
	return TRUE;
}

static gboolean
host_http_post(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	return return_id(lattice_plugin_host_http_post(self->plugin, arg_string(args, n_args, 0),
	                                               arg_string(args, n_args, 1), arg_string(args, n_args, 2), error),
	                 result);
}

#define FILE_HOST(fn, op, text)                                                                     \
	static gboolean                                                                                 \
	fn(                                                                                             \
		TallowSuet    *vm,                                                                          \
		const GValue  *args,                                                                        \
		guint          n_args,                                                                      \
		GValue        *result,                                                                      \
		gpointer       user_data,                                                                   \
		GError       **error                                                                        \
	){                                                                                              \
		LatticeSuetRuntime *self = user_data;                                                       \
                                                                                                    \
		(void)vm;                                                                                   \
		return return_id(lattice_plugin_host_file(self->plugin, op, arg_string(args, n_args, 0),     \
		                                          (text) ? arg_string(args, n_args, 1) : NULL, error), \
		                 result);                                                                   \
	}

FILE_HOST(host_file_read, "read", FALSE)
FILE_HOST(host_file_write, "write", TRUE)
FILE_HOST(host_file_append, "append", TRUE)
FILE_HOST(host_file_list, "list", FALSE)

static gboolean
host_show(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_show(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1), error);
}

static gboolean
host_json_get(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *value = NULL;

	(void)vm;
	if (!lattice_plugin_host_json_get(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1), &value,
	                                  error))
		return FALSE;
	if (result != NULL)
		set_optional_string(result, value);
	else
		g_free(value);
	return TRUE;
}

static gboolean
host_json_count(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gint64 n;

	(void)vm;
	(void)error;
	n = lattice_plugin_host_json_count(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1));
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_INT64);
		g_value_set_int64(result, n);
	}
	return TRUE;
}

static gboolean
host_uri_escape(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *escaped;

	(void)vm;
	(void)error;
	escaped = lattice_plugin_host_uri_escape(self->plugin, arg_string(args, n_args, 0));
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_STRING);
		g_value_take_string(result, escaped);
	}
	else
		g_free(escaped);
	return TRUE;
}

static gboolean
host_local_time(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *now = lattice_plugin_host_local_time(self->plugin);

	(void)vm;
	(void)args;
	(void)n_args;
	(void)error;
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_STRING);
		g_value_take_string(result, now);
	}
	else
		g_free(now);
	return TRUE;
}

static gboolean
host_widget_update(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_widget_update(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1),
	                                         error);
}

static gboolean
host_feed_parse(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *json;

	(void)vm;
	json = lattice_plugin_host_feed_parse(self->plugin, arg_string(args, n_args, 0), error);
	if (json == NULL)
		return FALSE;
	g_value_init(result, G_TYPE_STRING);
	g_value_take_string(result, json);
	return TRUE;
}

/* the i64 argument @i (0 when it is not one: the host function refuses it) */
static gint64
arg_int(
	const GValue *args,
	guint         n_args,
	guint         i
){
	return (i < n_args && G_VALUE_HOLDS_INT64(&args[i])) ? g_value_get_int64(&args[i]) : -1;
}

static gboolean
host_media_picker_open(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;
	gchar *id;

	(void)vm;
	id = lattice_plugin_host_media_picker_open(self->plugin, arg_string(args, n_args, 0), error);
	if (id == NULL)
		return FALSE;
	return return_id(id, result);
}

static gboolean
host_media_picker_group(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_media_picker_group(self->plugin, arg_string(args, n_args, 0),
	                                              arg_string(args, n_args, 1), error);
}

static gboolean
host_media_picker_add(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_media_picker_add(self->plugin, arg_string(args, n_args, 0),
	                                            arg_string(args, n_args, 1), arg_string(args, n_args, 2),
	                                            arg_string(args, n_args, 3), arg_string(args, n_args, 4),
	                                            arg_int(args, n_args, 5), arg_int(args, n_args, 6), error);
}

static gboolean
host_media_picker_done(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_media_picker_done(self->plugin, arg_string(args, n_args, 0),
	                                             arg_string(args, n_args, 1), arg_string(args, n_args, 2),
	                                             arg_string(args, n_args, 3), error);
}

static gboolean
host_media_picker_is_open(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)error;
	if (result != NULL)
	{
		g_value_init(result, G_TYPE_BOOLEAN);
		g_value_set_boolean(result, lattice_plugin_host_media_picker_is_open(self->plugin, arg_string(args, n_args, 0)));
	}
	return TRUE;
}

static gboolean
host_choice_add(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_choice_add(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1),
	                                      arg_string(args, n_args, 2), arg_string(args, n_args, 3),
	                                      arg_string(args, n_args, 4), arg_string(args, n_args, 5),
	                                      arg_string(args, n_args, 6), arg_string(args, n_args, 7), error);
}

static gboolean
host_choice_update(
	TallowSuet    *vm,
	const GValue  *args,
	guint          n_args,
	GValue        *result,
	gpointer       user_data,
	GError       **error
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)result;
	return lattice_plugin_host_choice_update(self->plugin, arg_string(args, n_args, 0), arg_string(args, n_args, 1),
	                                         arg_string(args, n_args, 2), arg_string(args, n_args, 3), error);
}

static const struct
{
	const gchar        *symbol;
	TallowSuetHostFunc  func;
} host_functions[] = {
	{ "lattice_tlw_log", host_log },
	{ "lattice_tlw_register_command", host_register_command },
	{ "lattice_tlw_send_message", host_send_message },
	{ "lattice_tlw_notify", host_notify },
	{ "lattice_tlw_storage_get", host_storage_get },
	{ "lattice_tlw_storage_set", host_storage_set },
	{ "lattice_tlw_storage_delete", host_storage_delete },
	{ "lattice_tlw_config_get", host_config_get },
	{ "lattice_tlw_setting", host_setting },
	{ "lattice_tlw_veto", host_veto },
	{ "lattice_tlw_set_timer", host_set_timer },
	{ "lattice_tlw_cancel_timer", host_cancel_timer },
	{ "lattice_tlw_http_get", host_http_get },
	{ "lattice_tlw_http_post", host_http_post },
	{ "lattice_tlw_file_read", host_file_read },
	{ "lattice_tlw_file_write", host_file_write },
	{ "lattice_tlw_file_append", host_file_append },
	{ "lattice_tlw_file_list", host_file_list },
	{ "lattice_tlw_show", host_show },
	{ "lattice_tlw_json_get", host_json_get },
	{ "lattice_tlw_json_count", host_json_count },
	{ "lattice_tlw_uri_escape", host_uri_escape },
	{ "lattice_tlw_local_time", host_local_time },
	{ "lattice_tlw_widget_update", host_widget_update },
	{ "lattice_tlw_feed_parse", host_feed_parse },
	{ "lattice_tlw_media_picker_open", host_media_picker_open },
	{ "lattice_tlw_media_picker_group", host_media_picker_group },
	{ "lattice_tlw_media_picker_add", host_media_picker_add },
	{ "lattice_tlw_media_picker_done", host_media_picker_done },
	{ "lattice_tlw_media_picker_is_open", host_media_picker_is_open },
	{ "lattice_tlw_choice_add", host_choice_add },
	{ "lattice_tlw_choice_update", host_choice_update },
};

/* print()/printerr() from a plugin go to lattice's log, never to stdout */
static void
on_output(
	TallowSuet  *vm,
	const gchar *text,
	gboolean     is_error,
	gpointer     user_data
){
	LatticeSuetRuntime *self = user_data;

	(void)vm;
	(void)is_error;
	if (self->plugin != NULL)
		lattice_plugin_host_log(self->plugin, text);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/*
 * std_dir:
 *
 * The Tallow standard library: the copy `make install` puts under the
 * data directory (the APK's, on Android), else the source tree's (development and tests).
 */
static gchar *
std_dir(void)
{
	g_autofree gchar *installed = NULL;

	installed = lattice_plugin_data_dir_internal("tallow-std");
	if (g_file_test(installed, G_FILE_TEST_IS_DIR))
		return g_steal_pointer(&installed);
	return g_strdup(LATTICE_TALLOW_DEV_STD_DIR);
}

/*
 * wrap_error:
 *
 * A failed load or call as a lattice error.  Host errors (our own domain:
 * DENIED, FAILED, IO) keep their code; everything suet reports (a compile
 * error, a panic, a limit, a sandbox refusal) is LATTICE_ERROR_PLUGIN.
 */
static void
wrap_error(
	GError       **error,
	GError        *local,
	const gchar   *what
){
	if (local->domain == LATTICE_ERROR)
		g_set_error(error, LATTICE_ERROR, local->code, "%s: %s", what, local->message);
	else
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", what, local->message);
}

/*
 * check_hook_signature:
 *
 * A declared hook must be `fn on_<hook>(ev: Event) -> own ?str`.
 */
static gboolean
check_hook_signature(
	LatticeSuetRuntime  *self,
	LatticePluginHook    hook,
	GError             **error
){
	g_auto(GStrv) types = NULL;
	g_autofree gchar *result = NULL;
	g_autoptr(GError) local = NULL;
	const gchar *function;

	function = lattice_plugin_hook_get_function(hook);
	if (!tallow_suet_get_function_signature(self->vm, function, NULL, &types, &result, NULL, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: declares the %s hook but defines no %s()",
		            lattice_plugin_get_id(self->plugin), lattice_plugin_hook_to_string(hook), function);
		return FALSE;
	}
	if (g_strv_length(types) != 1 || strcmp(types[0], "Event") != 0 || g_strcmp0(result, "?str") != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "%s: %s must be fn %s(ev: Event) -> own ?str", lattice_plugin_get_id(self->plugin),
		            function, function);
		return FALSE;
	}
	return TRUE;
}

/*
 * event_from_payload:
 *
 * The hook payload (a{sv}) as the host module's Event in its GVariant
 * form: an a{sv} with every field as a string ("" when the payload lacks
 * it or holds something that is not a string).
 */
static GVariant *
event_from_payload(
	GVariant *payload
){
	GVariantDict in;
	GVariantDict out;
	guint i;

	g_variant_dict_init(&in, payload);
	g_variant_dict_init(&out, NULL);
	for (i = 0; event_fields[i] != NULL; i++)
	{
		const gchar *s = NULL;

		if (!g_variant_dict_lookup(&in, event_fields[i], "&s", &s))
			s = "";
		g_variant_dict_insert_value(&out, event_fields[i], g_variant_new_string(s));
	}
	g_variant_dict_clear(&in);
	return g_variant_dict_end(&out);
}

/* ── runtime vfuncs ──────────────────────────────────────────────────── */

static void
suet_runtime_unload(
	LatticePluginRuntime *runtime
){
	LatticeSuetRuntime *self;

	self = LATTICE_SUET_RUNTIME(runtime);
	if (self->vm != NULL)
		g_signal_handlers_disconnect_by_data(self->vm, self);
	g_clear_object(&self->vm);
	self->plugin = NULL;
	self->prepared = FALSE;
}

/*
 * suet_runtime_prepare:
 *
 * Reads the entry (size-capped, UTF-8), builds the sandboxed VM, compiles
 * the module (the Tallow standard library is read from disk here) and
 * checks plugin_register and every declared hook's signature.  Nothing
 * runs and no host function is called: safe on a worker thread.
 */
static gboolean
suet_runtime_prepare(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticeSuetRuntime *self;
	g_autofree gchar *source = NULL;
	g_autofree gchar *std = NULL;
	g_autoptr(GError) local = NULL;
	const gchar *id;
	gsize len;
	guint hook;
	guint i;

	self = LATTICE_SUET_RUNTIME(runtime);
	suet_runtime_unload(runtime);
	self->plugin = plugin;
	id = lattice_plugin_get_id(plugin);

	/* the entry, size-capped and read here so suet sees text, not a path */
	if (!g_file_get_contents(lattice_plugin_get_entry_path(plugin), &source, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", id, local->message);
		return FALSE;
	}
	if (len > LATTICE_PLUGIN_ENTRY_MAX_BYTES || memchr(source, '\0', len) != NULL ||
	    !g_utf8_validate(source, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: entry script is too large or not text",
		            id);
		return FALSE;
	}

	/* the VM: sandboxed, no GIR, budgets, no capability granted at all */
	self->vm = tallow_suet_new();
	std = std_dir();
	tallow_suet_set_std_dir(self->vm, std);
	tallow_suet_set_sandbox(self->vm, TRUE);
	tallow_suet_set_restrict_gir(self->vm, TRUE);
	tallow_suet_set_max_steps(self->vm, self->max_steps);
	tallow_suet_set_max_memory(self->vm, self->max_memory);
	tallow_suet_set_max_depth(self->vm, SUET_MAX_DEPTH);
	tallow_suet_add_module_source(self->vm, "lattice", lattice_tallow_host_source);
	/* the modules: the manifest lists (a suite's shared library), read here
	 * like the entry: size-capped text */
	{
		const gchar * const *modules = lattice_plugin_get_modules_internal(plugin);

		for (i = 0; modules != NULL && modules[i] != NULL; i++)
		{
			g_autofree gchar *text = NULL;
			g_autofree gchar *base = g_path_get_basename(modules[i]);
			gsize size = 0;

			if (!g_file_get_contents(modules[i], &text, &size, &local) || size > LATTICE_PLUGIN_ENTRY_MAX_BYTES ||
			    memchr(text, '\0', size) != NULL || !g_utf8_validate(text, (gssize)size, NULL))
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: module %s cannot be read as text", id,
				            base);
				suet_runtime_unload(runtime);
				return FALSE;
			}
			base[strlen(base) - 4] = '\0';
			tallow_suet_add_module_source(self->vm, base, text);
		}
	}
	for (i = 0; i < G_N_ELEMENTS(host_functions); i++)
		tallow_suet_add_host_function(self->vm, host_functions[i].symbol, host_functions[i].func, self, NULL);
	g_signal_connect(self->vm, "output", G_CALLBACK(on_output), self);

	/* checking and compiling runs nothing: a plugin is a module */
	if (!tallow_suet_load_source(self->vm, lattice_plugin_get_entry_path(plugin), source, &local))
	{
		wrap_error(error, local, id);
		suet_runtime_unload(runtime);
		return FALSE;
	}
	if (!tallow_suet_has_function(self->vm, "plugin_register"))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: defines no plugin_register()", id);
		suet_runtime_unload(runtime);
		return FALSE;
	}

	/* every declared hook's function and signature, checked before any event */
	for (hook = LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED; hook <= LATTICE_PLUGIN_HOOK_LAST; hook++)
	{
		if (lattice_plugin_has_hook(plugin, (LatticePluginHook)hook) &&
		    !check_hook_signature(self, (LatticePluginHook)hook, error))
		{
			suet_runtime_unload(runtime);
			return FALSE;
		}
	}

	self->prepared = TRUE;
	return TRUE;
}

static gboolean
suet_runtime_load(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	LatticeSuetRuntime *self;
	g_autoptr(GError) local = NULL;

	self = LATTICE_SUET_RUNTIME(runtime);
	if ((!self->prepared || self->plugin != plugin) && !suet_runtime_prepare(runtime, plugin, error))
		return FALSE;
	self->prepared = FALSE;

	/* registration happens here and only here */
	if (!tallow_suet_call(self->vm, "plugin_register", NULL, 0, NULL, &local))
	{
		wrap_error(error, local, "plugin_register()");
		suet_runtime_unload(runtime);
		return FALSE;
	}
	return TRUE;
}

static gboolean
suet_runtime_call_hook(
	LatticePluginRuntime  *runtime,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	GError               **error
){
	LatticeSuetRuntime *self;
	g_autoptr(GError) local = NULL;
	GValue arg = G_VALUE_INIT;
	GValue ret = G_VALUE_INIT;
	const gchar *function;
	gboolean ok;

	self = LATTICE_SUET_RUNTIME(runtime);
	if (self->vm == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "the plugin is not loaded");
		return FALSE;
	}
	function = lattice_plugin_hook_get_function(hook);

	g_value_init(&arg, G_TYPE_VARIANT);
	g_value_set_variant(&arg, event_from_payload(payload));
	ok = tallow_suet_call(self->vm, function, &arg, 1, &ret, &local);
	g_value_unset(&arg);
	if (!ok)
	{
		wrap_error(error, local, function);
		return FALSE;
	}

	/* `?str`: a string is the hook's text, none is no result */
	if (result != NULL && G_VALUE_HOLDS_STRING(&ret) && g_value_get_string(&ret) != NULL)
	{
		GVariantDict dict;

		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert_value(&dict, "text", g_variant_new_string(g_value_get_string(&ret)));
		*result = g_variant_ref_sink(g_variant_dict_end(&dict));
	}
	if (G_IS_VALUE(&ret))
		g_value_unset(&ret);
	return TRUE;
}

#else /* !LATTICE_HAVE_SUET */

static gboolean
suet_runtime_load(
	LatticePluginRuntime  *runtime,
	LatticePlugin         *plugin,
	GError               **error
){
	(void)runtime;
	(void)event_fields;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	            "%s: this build of lattice has no Tallow runtime (SUET=0)", lattice_plugin_get_id(plugin));
	return FALSE;
}

static gboolean
suet_runtime_call_hook(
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
	            "this build of lattice has no Tallow runtime (SUET=0)");
	return FALSE;
}

static void
suet_runtime_unload(
	LatticePluginRuntime *runtime
){
	LATTICE_SUET_RUNTIME(runtime)->plugin = NULL;
}

#endif /* LATTICE_HAVE_SUET */

static void
lattice_suet_runtime_iface_init(
	LatticePluginRuntimeInterface *iface
){
#ifdef LATTICE_HAVE_SUET
	iface->prepare = suet_runtime_prepare;
#endif
	iface->load = suet_runtime_load;
	iface->call_hook = suet_runtime_call_hook;
	iface->unload = suet_runtime_unload;
}

static void
lattice_suet_runtime_dispose(
	GObject *object
){
	suet_runtime_unload(LATTICE_PLUGIN_RUNTIME(object));
	G_OBJECT_CLASS(lattice_suet_runtime_parent_class)->dispose(object);
}

static void
lattice_suet_runtime_class_init(
	LatticeSuetRuntimeClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_suet_runtime_dispose;
}

static void
lattice_suet_runtime_init(
	LatticeSuetRuntime *self
){
	self->max_steps = 10000000;
	self->max_memory = G_GINT64_CONSTANT(64) * 1024 * 1024;
}

/**
 * lattice_suet_runtime_new:
 * @max_steps: instruction budget per call (at least 1000)
 * @max_memory_bytes: heap limit of the plugin's VM, in bytes (at least
 *   1 MiB)
 *
 * A runtime for one Tallow plugin.  Usually made by
 * lattice_plugin_runtime_new_for_name() from `plugins.tallow_max_*`.
 *
 * Returns: (transfer full): a new #LatticeSuetRuntime
 */
LatticeSuetRuntime *
lattice_suet_runtime_new(
	gint64 max_steps,
	gint64 max_memory_bytes
){
	LatticeSuetRuntime *self;

	self = g_object_new(LATTICE_TYPE_SUET_RUNTIME, NULL);
	self->max_steps = MAX(max_steps, 1000);
	self->max_memory = MAX(max_memory_bytes, 1024 * 1024);
	return self;
}
