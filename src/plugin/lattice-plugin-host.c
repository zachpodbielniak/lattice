/* lattice-plugin-host.c - the host API every plugin runtime exposes
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The functions behind `lattice.log`, `lattice.register_command`,
 * `lattice.send_message`, `lattice.notify`, `lattice.storage_get`,
 * `lattice.storage_set`, `lattice.config_get`, `lattice.veto`,
 * `lattice.set_timer`, `lattice.cancel_timer`, `lattice.http_get` and the
 * rest (the media pickers' `lattice.media_picker_*` at the end), for
 * Lua and Tallow alike.  Every one is a gate out of the sandbox, so every one:
 *
 * - checks the plugin's grants first and refuses with LATTICE_ERROR_DENIED
 *   (deny by default: a capability is held only when plugins.grants lists
 *   it AND the manifest requested it);
 * - treats its arguments as untrusted: lengths capped, UTF-8 checked,
 *   identifiers validated;
 * - never hands the plugin anything secret: no tokens, keys, the store,
 *   other plugins' storage, or config outside `ui.*`.
 *
 * Errors raised here are host errors (DENIED, FAILED, IO), not plugin
 * crashes: the manager disables a plugin only for LATTICE_ERROR_PLUGIN.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"

#include <string.h>
#include <json-glib/json-glib.h>

#define PLUGIN_LOG_DOMAIN "LatticePlugin"

/*
 * lattice_plugin_sanitize_text:
 *
 * Valid UTF-8, control characters (newlines included) replaced by spaces,
 * truncated on a character boundary to at most @max_bytes.  Used for text
 * that ends up in logs or on screen outside a message body.
 */
gchar *
lattice_plugin_sanitize_text(
	const gchar *text,
	gsize        max_bytes
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	out = g_string_new(NULL);
	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		gsize n = (gsize)(g_utf8_next_char(p) - p);

		if (out->len + n > max_bytes)
			break;
		if (g_unichar_iscntrl(c))
			g_string_append_c(out, ' ');
		else
			g_string_append_len(out, p, (gssize)n);
	}
	return g_string_free(out, FALSE);
}

/*
 * require_capability:
 *
 * The one deny-by-default check every gated host function starts with.
 */
static gboolean
require_capability(
	LatticePlugin  *plugin,
	const gchar    *capability,
	const gchar    *function,
	GError        **error
){
	if (lattice_plugin_has_capability(plugin, capability))
		return TRUE;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
	            "plugin %s: lattice.%s needs the \"%s\" permission, which you have not approved "
	            "(Preferences, Plugins; or /plugins)",
	            lattice_plugin_get_id(plugin), function, capability);
	return FALSE;
}

/* a picker holds pictures to send (`media`) or cards to act on (`choices`):
 * its window and its groups need either */
static gboolean
require_picker(
	LatticePlugin  *plugin,
	const gchar    *function,
	GError        **error
){
	return lattice_plugin_has_capability(plugin, "choices") || require_capability(plugin, "media", function, error);
}

/* text a plugin passes: present, valid UTF-8, no NUL, within @max bytes */
static gboolean
check_text(
	const gchar  *what,
	const gchar  *text,
	gsize         max,
	gboolean      allow_empty,
	GError      **error
){
	if (text == NULL || (!allow_empty && *text == '\0') || strlen(text) > max ||
	    !g_utf8_validate(text, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "%s must be %sUTF-8 text of at most %" G_GSIZE_FORMAT " bytes",
		            what, allow_empty ? "" : "non-empty ", max);
		return FALSE;
	}
	return TRUE;
}

/*
 * lattice.log(message): an info-level line in the "LatticePlugin" log
 * domain, sanitized and capped.  Needs no capability.
 */
void
lattice_plugin_host_log(
	LatticePlugin *plugin,
	const gchar   *message
){
	g_autofree gchar *clean = NULL;

	clean = lattice_plugin_sanitize_text(message, LATTICE_PLUGIN_LOG_MAX);
	g_log(PLUGIN_LOG_DOMAIN, G_LOG_LEVEL_INFO, "%s: %s", lattice_plugin_get_id(plugin), clean);
}

/* a command name: [a-z0-9_-], 1 to 32 characters */
static gboolean
valid_command_name(
	const gchar *name
){
	gsize len;
	gsize i;

	len = name != NULL ? strlen(name) : 0;
	if (len == 0 || len > LATTICE_PLUGIN_COMMAND_NAME_MAX)
		return FALSE;
	for (i = 0; i < len; i++)
	{
		gchar c = name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
			return FALSE;
	}
	return TRUE;
}

/*
 * lattice.register_command(name, description): only while the plugin
 * registers (its load), only with the `commands` capability, only when
 * the manifest declares the `command` hook that will receive it.
 */
gboolean
lattice_plugin_host_register_command(
	LatticePlugin  *plugin,
	const gchar    *name,
	const gchar    *description,
	GError        **error
){
	g_autofree gchar *clean = NULL;
	LatticePluginManager *manager;

	if (!require_capability(plugin, "commands", "register_command", error))
		return FALSE;
	if (!lattice_plugin_is_registering(plugin))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "lattice.register_command is only available while the plugin loads");
		return FALSE;
	}
	if (!lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_COMMAND))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "lattice.register_command needs the \"command\" hook in the manifest");
		return FALSE;
	}
	if (!valid_command_name(name))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "command names are 1 to %d characters of a-z, 0-9, '-' and '_'",
		            LATTICE_PLUGIN_COMMAND_NAME_MAX);
		return FALSE;
	}
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "plugin %s has no manager",
		            lattice_plugin_get_id(plugin));
		return FALSE;
	}
	clean = lattice_plugin_sanitize_text(description, LATTICE_PLUGIN_DESCRIPTION_MAX);
	return lattice_plugin_manager_add_command(manager, plugin, name, clean, error);
}

/* a room id: `!opaque:server` or `!opaque` (room version 12), printable, no whitespace, at most 255 bytes */
static gboolean
valid_room_id(
	const gchar *room_id
){
	const gchar *p;

	if (room_id == NULL || room_id[0] != '!' || strlen(room_id) > LATTICE_PLUGIN_ROOM_ID_MAX ||
	    room_id[1] == '\0' || room_id[1] == ':')
		return FALSE;
	for (p = room_id; *p != '\0'; p++)
	{
		if ((guchar)*p <= 0x20 || (guchar)*p == 0x7f)
			return FALSE;
	}
	return g_utf8_validate(room_id, -1, NULL);
}

/*
 * lattice.send_message(room_id, text): `send_messages` only, a valid room
 * id, at most LATTICE_PLUGIN_MAX_SENDS_PER_CALL per call.  The message
 * goes out through the manager's ::send-message signal, which the sync
 * layer (and LatticeApp::plugin-send-message) connects to.
 */
gboolean
lattice_plugin_host_send_message(
	LatticePlugin  *plugin,
	const gchar    *room_id,
	const gchar    *text,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "send_messages", "send_message", error))
		return FALSE;
	if (!valid_room_id(room_id))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "lattice.send_message: invalid room id");
		return FALSE;
	}
	if (!check_text("lattice.send_message: text", text, LATTICE_PLUGIN_TEXT_MAX, FALSE, error))
		return FALSE;
	if (!lattice_plugin_count_send(plugin))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "lattice.send_message: at most %d messages per call", LATTICE_PLUGIN_MAX_SENDS_PER_CALL);
		return FALSE;
	}
	manager = lattice_plugin_get_manager(plugin);
	if (manager != NULL)
		lattice_plugin_manager_emit_send_message(manager, plugin, room_id, text);
	return TRUE;
}

/*
 * lattice.notify(title, body): `notify` only; both sanitized to plain
 * one-line text (notifications are rendered by a daemon we do not own).
 */
gboolean
lattice_plugin_host_notify(
	LatticePlugin  *plugin,
	const gchar    *title,
	const gchar    *body,
	GError        **error
){
	g_autofree gchar *clean_title = NULL;
	g_autofree gchar *clean_body = NULL;
	LatticePluginManager *manager;

	if (!require_capability(plugin, "notify", "notify", error))
		return FALSE;
	if (!check_text("lattice.notify: title", title, LATTICE_PLUGIN_DESCRIPTION_MAX, FALSE, error) ||
	    !check_text("lattice.notify: body", body, 4096, TRUE, error))
		return FALSE;
	clean_title = lattice_plugin_sanitize_text(title, LATTICE_PLUGIN_DESCRIPTION_MAX);
	clean_body = lattice_plugin_sanitize_text(body, 4096);
	manager = lattice_plugin_get_manager(plugin);
	return manager == NULL || lattice_plugin_manager_emit_notify(manager, plugin, clean_title, clean_body, error);
}

/* ── show: text to read ──────────────────────────────────────────────── */

/* @text kept to lines: line breaks and tabs stay, other control
 * characters go, at most @max_bytes */
static gchar *
sanitize_lines(
	const gchar *text,
	gsize        max_bytes
){
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = valid; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);
		gsize n = (gsize)(g_utf8_next_char(p) - p);

		if (out->len + n > max_bytes)
			break;
		if (c == '\n' || c == '\t')
			g_string_append_c(out, (gchar)c);
		else if (!g_unichar_iscntrl(c))
			g_string_append_len(out, p, (gssize)n);
	}
	return g_string_free(out, FALSE);
}

/*
 * lattice.show(title, text): a command's answer of more than a line (a
 * list, a report), shown to read and select until closed.  Capability
 * `commands` (what the user asked for answers them).  Title one line, at
 * most LATTICE_PLUGIN_DESCRIPTION_MAX bytes; text at most 64 KiB, lines
 * kept.
 */
gboolean
lattice_plugin_host_show(
	LatticePlugin  *plugin,
	const gchar    *title,
	const gchar    *text,
	GError        **error
){
	g_autofree gchar *clean_title = NULL;
	g_autofree gchar *clean_text = NULL;
	LatticePluginManager *manager;

	if (!require_capability(plugin, "commands", "show", error))
		return FALSE;
	if (!check_text("lattice.show: title", title, LATTICE_PLUGIN_DESCRIPTION_MAX, FALSE, error) ||
	    !check_text("lattice.show: text", text, LATTICE_PLUGIN_HTTP_MAX_BYTES, TRUE, error))
		return FALSE;
	clean_title = lattice_plugin_sanitize_text(title, LATTICE_PLUGIN_DESCRIPTION_MAX);
	clean_text = sanitize_lines(text, LATTICE_PLUGIN_HTTP_MAX_BYTES);
	manager = lattice_plugin_get_manager(plugin);
	return manager == NULL || lattice_plugin_manager_emit_show(manager, plugin, clean_title, clean_text, error);
}

/*
 * lattice.local_time(): the local date and time now, "YYYY-MM-DD HH:MM"
 * (what Lua's os.date gives a Lua plugin; Tallow has no clock of its own
 * in the sandbox).  No capability.
 */
gchar *
lattice_plugin_host_local_time(
	LatticePlugin *plugin
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();

	(void)plugin;
	return g_date_time_format(now, "%Y-%m-%d %H:%M");
}

/* ── JSON and URLs (no capability: they only compute) ────────────────── */

/* the last document parsed: a plugin reading many values from one answer
 * parses it once (the plugins run on the main loop only) */
static gchar *json_last_text;
static JsonParser *json_last_parser;

/* @text's root, parsed (or the last one again); NULL when it is not JSON */
static JsonNode *
json_root(
	const gchar *text
){
	g_autoptr(JsonParser) parser = NULL;

	if (text == NULL || strlen(text) > LATTICE_PLUGIN_HTTP_MAX_BYTES * 16)
		return NULL;
	if (json_last_text != NULL && strcmp(json_last_text, text) == 0)
		return json_last_parser != NULL ? json_parser_get_root(json_last_parser) : NULL;
	g_free(json_last_text);
	g_clear_object(&json_last_parser);
	json_last_text = g_strdup(text);
	parser = json_parser_new_immutable();
	if (!json_parser_load_from_data(parser, text, -1, NULL) || json_parser_get_root(parser) == NULL)
		return NULL;
	json_last_parser = g_steal_pointer(&parser);
	return json_parser_get_root(json_last_parser);
}

/* @path ("records.0.name": members by name, array elements by number;
 * "" the whole document) from @root; NULL when there is none */
static JsonNode *
json_walk(
	JsonNode    *root,
	const gchar *path
){
	g_auto(GStrv) parts = NULL;
	JsonNode *node = root;
	guint i;

	if (root == NULL || path == NULL || *path == '\0')
		return root;
	parts = g_strsplit(path, ".", 64);
	for (i = 0; node != NULL && parts[i] != NULL; i++)
	{
		if (JSON_NODE_HOLDS_OBJECT(node))
			node = json_object_get_member(json_node_get_object(node), parts[i]);
		else if (JSON_NODE_HOLDS_ARRAY(node))
		{
			JsonArray *array = json_node_get_array(node);
			gchar *end = NULL;
			guint64 index = g_ascii_strtoull(parts[i], &end, 10);

			if (*parts[i] == '\0' || end == NULL || *end != '\0' || index >= json_array_get_length(array))
				return NULL;
			node = json_array_get_element(array, (guint)index);
		}
		else
			return NULL;
	}
	return node;
}

/*
 * lattice.json_get(text, path): the value at @path in the JSON @text as
 * text: a string as it is, a number as digits, true / false, an object
 * or array as compact JSON; none for null, a missing value or text that
 * is not JSON.  No capability.
 */
gboolean
lattice_plugin_host_json_get(
	LatticePlugin  *plugin,
	const gchar    *text,
	const gchar    *path,
	gchar         **value,
	GError        **error
){
	JsonNode *node;

	(void)plugin;
	(void)error;
	*value = NULL;
	node = json_walk(json_root(text), path);
	if (node == NULL || JSON_NODE_HOLDS_NULL(node))
		return TRUE;
	if (JSON_NODE_HOLDS_VALUE(node))
	{
		GType type = json_node_get_value_type(node);

		if (type == G_TYPE_STRING)
			*value = g_strdup(json_node_get_string(node));
		else if (type == G_TYPE_BOOLEAN)
			*value = g_strdup(json_node_get_boolean(node) ? "true" : "false");
		else if (type == G_TYPE_INT64)
			*value = g_strdup_printf("%" G_GINT64_FORMAT, json_node_get_int(node));
		else
		{
			gchar buffer[G_ASCII_DTOSTR_BUF_SIZE];

			*value = g_strdup(g_ascii_dtostr(buffer, sizeof buffer, json_node_get_double(node)));
		}
		return TRUE;
	}
	*value = json_to_string(node, FALSE);
	return TRUE;
}

/*
 * lattice.json_count(text, path): how many elements the array (members
 * the object) at @path has; -1 when there is none there.  No capability.
 */
gint64
lattice_plugin_host_json_count(
	LatticePlugin *plugin,
	const gchar   *text,
	const gchar   *path
){
	JsonNode *node;

	(void)plugin;
	node = json_walk(json_root(text), path);
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
		return (gint64)json_array_get_length(json_node_get_array(node));
	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
		return (gint64)json_object_get_size(json_node_get_object(node));
	return -1;
}

/*
 * lattice.uri_escape(text): @text for a URL's path segment or query
 * value: everything but letters, digits and -._~ percent-encoded.
 */
gchar *
lattice_plugin_host_uri_escape(
	LatticePlugin *plugin,
	const gchar   *text
){
	(void)plugin;
	return g_uri_escape_string(text != NULL ? text : "", NULL, FALSE);
}

/* ── timers ──────────────────────────────────────────────────────────── */

/*
 * lattice_plugin_host_set_timer:
 *
 * lattice.set_timer(name, seconds, repeat): on_timer(ev) with ev.name
 * after @seconds (1 .. 86400), once or repeatedly.  No capability (a
 * timer only calls the plugin itself), but the manifest must declare
 * the timer hook; names are 1 .. 64 printable characters; at most 16
 * timers per plugin.
 */
gboolean
lattice_plugin_host_set_timer(
	LatticePlugin  *plugin,
	const gchar    *name,
	gint64          seconds,
	gboolean        repeat,
	GError        **error
){
	LatticePluginManager *manager;

	if (!check_text("lattice.set_timer: name", name, 64, FALSE, error))
		return FALSE;
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return FALSE;
	}
	return lattice_plugin_manager_set_timer_internal(manager, plugin, name, seconds, repeat, error);
}

/* lattice.cancel_timer(name). */
void
lattice_plugin_host_cancel_timer(
	LatticePlugin *plugin,
	const gchar   *name
){
	LatticePluginManager *manager = lattice_plugin_get_manager(plugin);

	if (manager != NULL && name != NULL)
		lattice_plugin_manager_cancel_timer_internal(manager, plugin, name);
}

/* ── network ─────────────────────────────────────────────────────────── */

/*
 * lattice_plugin_host_http_get:
 *
 * lattice.http_get(url) with the `network` capability: an https:// GET
 * through matrix.proxy; returns the request id the answer
 * (on_http_response) carries.
 */
gchar *
lattice_plugin_host_http_get(
	LatticePlugin  *plugin,
	const gchar    *url,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "network", "http_get", error))
		return NULL;
	if (!check_text("lattice.http_get: url", url, 2048, FALSE, error))
		return NULL;
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return NULL;
	}
	return lattice_plugin_manager_http_request_internal(manager, plugin, "GET", url, NULL, NULL, error);
}

/*
 * lattice_plugin_host_http_post:
 *
 * lattice.http_post(url, body, content_type) with the `network`
 * capability: an https:// POST to a site the manifest lists; returns the
 * request id the answer (on_http_response) carries.
 */
gchar *
lattice_plugin_host_http_post(
	LatticePlugin  *plugin,
	const gchar    *url,
	const gchar    *body,
	const gchar    *content_type,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "network", "http_post", error))
		return NULL;
	if (!check_text("lattice.http_post: url", url, 2048, FALSE, error))
		return NULL;
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return NULL;
	}
	return lattice_plugin_manager_http_request_internal(manager, plugin, "POST", url, body != NULL ? body : "",
	                                                    content_type != NULL && *content_type != '\0' ? content_type
	                                                                                                : NULL,
	                                                    error);
}

/* ── files ───────────────────────────────────────────────────────────── */

/*
 * lattice_plugin_host_file:
 * @op: "read", "write", "append" or "list"
 *
 * lattice.file_read(path), file_write(path, text), file_append(path,
 * text), file_list(path) with the `files` capability; done off the main
 * loop, the result arriving as on_file_result(ev); returns its id.
 */
gchar *
lattice_plugin_host_file(
	LatticePlugin  *plugin,
	const gchar    *op,
	const gchar    *path,
	const gchar    *text,
	GError        **error
){
	LatticePluginManager *manager;
	g_autofree gchar *function = g_strconcat("file_", op, NULL);

	if (!require_capability(plugin, "files", function, error))
		return NULL;
	if (!check_text("lattice.file: path", path, 1024, FALSE, error))
		return NULL;
	if (text != NULL && !check_text("lattice.file: text", text, LATTICE_PLUGIN_FILE_MAX_BYTES, TRUE, error))
		return NULL;
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return NULL;
	}
	return lattice_plugin_manager_file_internal(manager, plugin, op, path, text, error);
}

/* ── storage ─────────────────────────────────────────────────────────── */

/*
 * lattice_plugin_host_widget_update:
 *
 * lattice.widget_update(instance, data) with the `widgets` capability: a
 * widget's data, sent after its on_widget returned none (typically from
 * on_http_response).  The instance id is checked and the JSON size-capped
 * here; the data itself is read (strictly) by the widget provider, and
 * reaches the screen only for a widget of this plugin.
 */
gboolean
lattice_plugin_host_widget_update(
	LatticePlugin  *plugin,
	const gchar    *instance_id,
	const gchar    *json,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "widgets", "widget_update", error))
		return FALSE;
	if (!lattice_widget_instance_validate_id(instance_id, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.widget_update: not a widget id");
		return FALSE;
	}
	if (!check_text("lattice.widget_update: data", json, LATTICE_WIDGET_DATA_JSON_MAX, TRUE, error))
		return FALSE;
	manager = lattice_plugin_get_manager(plugin);
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return FALSE;
	}
	return lattice_plugin_manager_emit_widget_update_internal(manager, plugin, instance_id, json, error);
}

/*
 * lattice_plugin_host_feed_parse:
 *
 * lattice.feed_parse(text): an RSS or Atom document as JSON
 * (lattice_feed_parse()).  Pure computation on text the plugin already
 * has, so no capability; the text is size-capped.
 */
gchar *
lattice_plugin_host_feed_parse(
	LatticePlugin  *plugin,
	const gchar    *text,
	GError        **error
){
	(void)plugin;
	if (!check_text("lattice.feed_parse: text", text, LATTICE_FEED_MAX_BYTES, TRUE, error))
		return NULL;
	return lattice_feed_parse(text, -1, 0, error);
}

/*
 * lattice_plugin_host_storage_path:
 *
 * $XDG_DATA_HOME/lattice/plugin-data/<id>.json.  The id is validated
 * ([a-z0-9-]) so it is a safe file name; no plugin can name another's file.
 */
gchar *
lattice_plugin_host_storage_path(
	LatticePlugin *plugin
){
	g_autofree gchar *file = NULL;

	file = g_strconcat(lattice_plugin_get_id(plugin), ".json", NULL);
	return g_build_filename(g_get_user_data_dir(), "lattice", "plugin-data", file, NULL);
}

/*
 * lattice_plugin_host_storage_load:
 *
 * The plugin's store as a JSON object (empty when there is no file yet).
 * A file over the cap or not a JSON object is an error, never silently
 * replaced.  Reads the disk (through @manager, so writes still queued
 * count): call it on a worker thread, never the main loop.  Touches only
 * @plugin's immutable manifest data.
 *
 * Returns: (transfer full) (nullable): the store
 */
JsonObject *
lattice_plugin_host_storage_load(
	LatticePluginManager  *manager,
	LatticePlugin         *plugin,
	GError               **error
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	JsonNode *root;
	gsize len = 0;

	path = lattice_plugin_host_storage_path(plugin);
	if (!lattice_plugin_manager_storage_read_internal(manager, path, &text, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "plugin storage for %s cannot be read",
		            lattice_plugin_get_id(plugin));
		return NULL;
	}
	if (text == NULL)
		return json_object_new();
	if (len > LATTICE_PLUGIN_STORAGE_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "plugin storage for %s is over its size cap",
		            lattice_plugin_get_id(plugin));
		return NULL;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, text, (gssize)len, NULL) ||
	    (root = json_parser_get_root(parser)) == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "plugin storage for %s is corrupt",
		            lattice_plugin_get_id(plugin));
		return NULL;
	}
	return json_object_ref(json_node_get_object(root));
}

/* a storage key: non-empty UTF-8, at most LATTICE_PLUGIN_KEY_MAX bytes */
static gboolean
check_key(
	const gchar  *key,
	GError      **error
){
	return check_text("storage key", key, LATTICE_PLUGIN_KEY_MAX, FALSE, error);
}

/*
 * lattice.storage_get(key) -> string or nil: `storage` only.  @value is
 * NULL (and TRUE returned) when the key is absent.  Answers from the
 * store read before the plugin loaded: no disk access.
 */
gboolean
lattice_plugin_host_storage_get(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
){
	JsonObject *store;
	JsonNode *member;

	*value = NULL;
	if (!require_capability(plugin, "storage", "storage_get", error) || !check_key(key, error))
		return FALSE;
	store = lattice_plugin_get_storage_internal(plugin, error);
	if (store == NULL)
		return FALSE;
	member = json_object_get_member(store, key);
	if (member != NULL && JSON_NODE_HOLDS_VALUE(member) && json_node_get_value_type(member) == G_TYPE_STRING)
		*value = g_strdup(json_node_get_string(member));
	return TRUE;
}

/*
 * lattice.storage_set(key, value): `storage` only; a NULL @value deletes
 * the key.  The whole store stays under LATTICE_PLUGIN_STORAGE_MAX_BYTES
 * (refused otherwise, nothing changed).  The store in memory changes at
 * once; the file is written by the manager's storage thread, atomically,
 * 0600, in a 0700 directory, never by the main loop.
 */
gboolean
lattice_plugin_host_storage_set(
	LatticePlugin  *plugin,
	const gchar    *key,
	const gchar    *value,
	GError        **error
){
	g_autoptr(JsonObject) copy = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	LatticePluginManager *manager;
	JsonObject *store;
	GList *members;
	GList *l;
	gsize len;

	if (!require_capability(plugin, "storage", "storage_set", error) || !check_key(key, error))
		return FALSE;
	if (value != NULL && !check_text("storage value", value, LATTICE_PLUGIN_STORAGE_MAX_BYTES, TRUE, error))
		return FALSE;
	manager = lattice_plugin_get_manager(plugin);
	store = lattice_plugin_get_storage_internal(plugin, error);
	if (store == NULL)
		return FALSE;
	if (manager == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
		return FALSE;
	}

	/* the change on a copy, so a store over the cap leaves the old one */
	copy = json_object_new();
	members = json_object_get_members(store);
	for (l = members; l != NULL; l = l->next)
		if (value != NULL || strcmp(l->data, key) != 0)
			json_object_set_member(copy, l->data, json_node_copy(json_object_get_member(store, l->data)));
	g_list_free(members);
	if (value != NULL)
		json_object_set_string_member(copy, key, value);

	root = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(root, copy);
	text = json_to_string(root, FALSE);
	len = strlen(text);
	if (len > LATTICE_PLUGIN_STORAGE_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO,
		            "plugin storage for %s would exceed its %d-byte cap", lattice_plugin_get_id(plugin),
		            LATTICE_PLUGIN_STORAGE_MAX_BYTES);
		return FALSE;
	}
	lattice_plugin_set_storage_internal(plugin, copy, NULL);
	path = lattice_plugin_host_storage_path(plugin);
	lattice_plugin_manager_storage_write_internal(manager, path, g_steal_pointer(&text), len, key, value);
	return TRUE;
}

/*
 * lattice.setting(key) -> string or nil: the plugin's own setting (what
 * the user set on the plugins page, else the manifest's default); no
 * capability, since it is the plugin's own configuration.  Toggles are
 * "true" or "false".  An unknown key or a setting with no value is nil.
 */
gboolean
lattice_plugin_host_setting(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
){
	*value = NULL;
	if (key == NULL || !g_utf8_validate(key, -1, NULL) || strlen(key) > 32)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.setting: a setting key");
		return FALSE;
	}
	*value = g_strdup(lattice_plugin_get_setting(plugin, key));
	return TRUE;
}

/*
 * lattice.config_get(key) -> string or nil: needs no capability, but only
 * `ui.*` options are readable (appearance, never accounts, paths or
 * security settings).  Lists come back comma-separated.
 */
gboolean
lattice_plugin_host_config_get(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
){
	const LatticeConfigOption *option;
	LatticePluginManager *manager;
	LatticeConfig *config;

	*value = NULL;
	if (key == NULL || !g_str_has_prefix(key, "ui."))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "lattice.config_get: only ui.* options are readable by plugins");
		return FALSE;
	}
	option = lattice_config_schema_lookup(key);
	manager = lattice_plugin_get_manager(plugin);
	if (option == NULL || option->type == LATTICE_CONFIG_TYPE_SECTION || manager == NULL)
		return TRUE;
	config = lattice_plugin_manager_get_config(manager);
	switch (option->type)
	{
	case LATTICE_CONFIG_TYPE_BOOLEAN:
		*value = g_strdup(lattice_config_get_boolean(config, key) ? "true" : "false");
		break;
	case LATTICE_CONFIG_TYPE_INT:
		*value = g_strdup_printf("%" G_GINT64_FORMAT, lattice_config_get_int(config, key));
		break;
	case LATTICE_CONFIG_TYPE_STRING_LIST:
	{
		g_auto(GStrv) list = lattice_config_get_string_list(config, key);

		*value = g_strjoinv(",", list);
		break;
	}
	case LATTICE_CONFIG_TYPE_STRING:
	case LATTICE_CONFIG_TYPE_ENUM:
	case LATTICE_CONFIG_TYPE_SECTION:
	default:
		*value = lattice_config_get_string(config, key);
		break;
	}
	return TRUE;
}

/*
 * lattice.veto(reason): only inside on_before_send; stops the send.
 */
gboolean
lattice_plugin_host_veto(
	LatticePlugin  *plugin,
	const gchar    *reason,
	GError        **error
){
	g_autofree gchar *clean = NULL;

	if (lattice_plugin_get_call_hook(plugin) != LATTICE_PLUGIN_HOOK_BEFORE_SEND)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "lattice.veto is only available in on_before_send");
		return FALSE;
	}
	clean = lattice_plugin_sanitize_text(reason, LATTICE_PLUGIN_DESCRIPTION_MAX);
	lattice_plugin_set_veto(plugin, clean);
	return TRUE;
}

/* ── media pickers (the `media` capability) ──────────────────────────── */

/* the manager of a loaded plugin, or NULL with @error set */
static LatticePluginManager *
loaded_manager(
	LatticePlugin  *plugin,
	GError        **error
){
	LatticePluginManager *manager = lattice_plugin_get_manager(plugin);

	if (manager == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the plugin is not loaded");
	return manager;
}

/*
 * lattice_plugin_host_media_picker_open:
 *
 * lattice.media_picker_open(title) with `media` or `choices`: a picker
 * for the room the user's /command was typed in, only inside
 * on_command.  Returns its id (the plugin's earlier picker closes).
 */
gchar *
lattice_plugin_host_media_picker_open(
	LatticePlugin  *plugin,
	const gchar    *title,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_picker(plugin, "media_picker_open", error))
		return NULL;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return NULL;
	return lattice_plugin_manager_picker_open_internal(manager, plugin, title, error);
}

/* lattice.media_picker_group(id, group): a group (tab) shown loading */
gboolean
lattice_plugin_host_media_picker_group(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_picker(plugin, "media_picker_group", error))
		return FALSE;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return FALSE;
	return lattice_plugin_manager_picker_group_internal(manager, plugin, id, group, error);
}

/*
 * lattice.media_picker_add(id, group, title, preview_url, url, width,
 * height): a picture; both URLs must be in the network scope (checked
 * by the manager), the texts are cleaned, at most
 * LATTICE_MEDIA_PICKER_MAX_ITEMS per picker.
 */
gboolean
lattice_plugin_host_media_picker_add(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *title,
	const gchar    *preview_url,
	const gchar    *url,
	gint64          width,
	gint64          height,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "media", "media_picker_add", error) ||
	    !require_capability(plugin, "network", "media_picker_add", error))
		return FALSE;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return FALSE;
	return lattice_plugin_manager_picker_add_internal(manager, plugin, id, group, title, preview_url, url, width,
	                                                  height, error);
}

/* lattice.media_picker_done(id, group, status, next): the group is done */
gboolean
lattice_plugin_host_media_picker_done(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *status,
	const gchar    *next,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_picker(plugin, "media_picker_done", error))
		return FALSE;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return FALSE;
	return lattice_plugin_manager_picker_done_internal(manager, plugin, id, group, status, next, error);
}

/* lattice.media_picker_is_open(id): whether the user still has it open */
gboolean
lattice_plugin_host_media_picker_is_open(
	LatticePlugin *plugin,
	const gchar   *id
){
	LatticePluginManager *manager = lattice_plugin_get_manager(plugin);

	return manager != NULL && lattice_plugin_manager_picker_is_open_internal(manager, plugin, id);
}

/*
 * lattice.choice_add(id, group, token, title, note, detail, preview_url,
 * actions) with `choices`: a card in a picker's group.  A poster needs
 * `network` too, as its site is checked against that scope.
 */
gboolean
lattice_plugin_host_choice_add(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *token,
	const gchar    *title,
	const gchar    *note,
	const gchar    *detail,
	const gchar    *preview_url,
	const gchar    *actions,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "choices", "choice_add", error) ||
	    (preview_url != NULL && *preview_url != '\0' && !require_capability(plugin, "network", "choice_add", error)))
		return FALSE;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return FALSE;
	return lattice_plugin_manager_choice_add_internal(manager, plugin, id, group, token, title, note, detail,
	                                                  preview_url, actions, error);
}

/* lattice.choice_update(id, token, note, actions): how it went with a card */
gboolean
lattice_plugin_host_choice_update(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *token,
	const gchar    *note,
	const gchar    *actions,
	GError        **error
){
	LatticePluginManager *manager;

	if (!require_capability(plugin, "choices", "choice_update", error))
		return FALSE;
	manager = loaded_manager(plugin, error);
	if (manager == NULL)
		return FALSE;
	return lattice_plugin_manager_choice_update_internal(manager, plugin, id, token, note, actions, error);
}
