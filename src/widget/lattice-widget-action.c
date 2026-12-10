/* lattice-widget-action.c - what activating a widget row does
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A widget's row (an issue, a message, a headline) can do one thing when
 * the user activates it.  The action is data, built and checked here, and
 * carried out by the frontend:
 *
 *   - open_room / open_event: ids are checked as Matrix ids, so a plugin
 *     cannot point a row at anything else.
 *   - open_uri: http, https, mailto and matrix links only, one line, at
 *     most LATTICE_WIDGET_ACTION_URI_MAX bytes.  The frontend always asks
 *     before handing it to the desktop (needs_confirmation()).
 *   - run_command: a lattice command line, one line.  Only built-in
 *     widgets make these; lattice_widget_data_new_from_json() refuses them
 *     in a plugin's data.
 *   - plugin: an id and a payload, given back to the plugin's
 *     `widget_action` hook; nothing outside the plugin happens.
 */

#include "lattice.h"
#include "matrix-glib.h"

#include <string.h>

struct _LatticeWidgetAction
{
	gint                     ref_count;
	LatticeWidgetActionKind  kind;
	gchar                   *room_id;
	gchar                   *event_id;
	gchar                   *uri;
	gchar                   *command;
	gchar                   *id;
	gchar                   *payload;
};

G_DEFINE_BOXED_TYPE(LatticeWidgetAction, lattice_widget_action, lattice_widget_action_ref, lattice_widget_action_unref)

static const GEnumValue kind_values[] = {
	{ LATTICE_WIDGET_ACTION_OPEN_ROOM, "LATTICE_WIDGET_ACTION_OPEN_ROOM", "open-room" },
	{ LATTICE_WIDGET_ACTION_OPEN_EVENT, "LATTICE_WIDGET_ACTION_OPEN_EVENT", "open-event" },
	{ LATTICE_WIDGET_ACTION_OPEN_URI, "LATTICE_WIDGET_ACTION_OPEN_URI", "open-uri" },
	{ LATTICE_WIDGET_ACTION_RUN_COMMAND, "LATTICE_WIDGET_ACTION_RUN_COMMAND", "run-command" },
	{ LATTICE_WIDGET_ACTION_PLUGIN, "LATTICE_WIDGET_ACTION_PLUGIN", "plugin" },
	{ 0, NULL, NULL }
};

/**
 * lattice_widget_action_kind_get_type:
 *
 * Returns: the #GType of #LatticeWidgetActionKind
 */
GType
lattice_widget_action_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeWidgetActionKind"),
		                                              kind_values));
	return (GType)id;
}

/* a fresh action of @kind, every string NULL */
static LatticeWidgetAction *
action_new(
	LatticeWidgetActionKind kind
){
	LatticeWidgetAction *self = g_new0(LatticeWidgetAction, 1);

	self->ref_count = 1;
	self->kind = kind;
	return self;
}

/*
 * one_line:
 *
 * Whether @text is valid UTF-8, at most @max bytes, and free of control
 * characters (so it cannot break a label, a terminal or a command line).
 */
static gboolean
one_line(
	const gchar *text,
	gsize        max
){
	const gchar *p;
	gsize len;

	if (text == NULL)
		return FALSE;
	len = strlen(text);
	if (len == 0 || len > max || !g_utf8_validate(text, (gssize)len, NULL))
		return FALSE;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c))
			return FALSE;
	}
	return TRUE;
}

/* the schemes a widget link may use: nothing that runs or reads locally */
static gboolean
allowed_scheme(
	const gchar *uri
){
	static const gchar * const schemes[] = { "https", "http", "mailto", "matrix", NULL };
	g_autofree gchar *scheme = g_uri_parse_scheme(uri);
	g_autofree gchar *lower = NULL;

	if (scheme == NULL)
		return FALSE;
	lower = g_ascii_strdown(scheme, -1);
	return g_strv_contains(schemes, lower);
}

/**
 * lattice_widget_action_new_open_room:
 * @room_id: a Matrix room id
 * @error: return location for a #GError, or %NULL
 *
 * An action that opens @room_id.  A value that is not a room id is
 * %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the action, or %NULL on error
 */
LatticeWidgetAction *
lattice_widget_action_new_open_room(
	const gchar  *room_id,
	GError      **error
){
	LatticeWidgetAction *self;

	if (room_id == NULL || !matrix_id_is_valid_room_id(room_id))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room id");
		return NULL;
	}
	self = action_new(LATTICE_WIDGET_ACTION_OPEN_ROOM);
	self->room_id = g_strdup(room_id);
	return self;
}

/**
 * lattice_widget_action_new_open_event:
 * @room_id: a Matrix room id
 * @event_id: a Matrix event id in that room
 * @error: return location for a #GError, or %NULL
 *
 * An action that opens @room_id at @event_id.  Either value not being a
 * Matrix id is %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the action, or %NULL on error
 */
LatticeWidgetAction *
lattice_widget_action_new_open_event(
	const gchar  *room_id,
	const gchar  *event_id,
	GError      **error
){
	LatticeWidgetAction *self;

	if (room_id == NULL || !matrix_id_is_valid_room_id(room_id) || event_id == NULL ||
	    !matrix_id_is_valid_event_id(event_id))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room and event id");
		return NULL;
	}
	self = action_new(LATTICE_WIDGET_ACTION_OPEN_EVENT);
	self->room_id = g_strdup(room_id);
	self->event_id = g_strdup(event_id);
	return self;
}

/**
 * lattice_widget_action_new_open_uri:
 * @uri: an http, https, mailto or matrix URI
 * @error: return location for a #GError, or %NULL
 *
 * An action that opens a link.  Only http, https, mailto and matrix links
 * of one line, at most %LATTICE_WIDGET_ACTION_URI_MAX bytes, are taken;
 * anything else (file:, javascript:, a scheme that runs a program) is
 * %LATTICE_ERROR_INVALID.  Frontends ask the user before opening one
 * (lattice_widget_action_needs_confirmation()).
 *
 * Returns: (transfer full) (nullable): the action, or %NULL on error
 */
LatticeWidgetAction *
lattice_widget_action_new_open_uri(
	const gchar  *uri,
	GError      **error
){
	LatticeWidgetAction *self;

	if (!one_line(uri, LATTICE_WIDGET_ACTION_URI_MAX) || strchr(uri, ' ') != NULL || !allowed_scheme(uri))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "a widget link must be one http, https, mailto or matrix URI");
		return NULL;
	}
	self = action_new(LATTICE_WIDGET_ACTION_OPEN_URI);
	self->uri = g_strdup(uri);
	return self;
}

/**
 * lattice_widget_action_new_run_command:
 * @line: a lattice command line, e.g. `threads` or `switch-room !a:b`
 * @error: return location for a #GError, or %NULL
 *
 * An action that runs a lattice command (lattice_commands_run()).  The
 * command name is lower-case letters, digits and `-`; the line is one
 * line of at most %LATTICE_WIDGET_ACTION_TEXT_MAX bytes.  Built-in
 * widgets only: a plugin's data never carries one.
 *
 * Returns: (transfer full) (nullable): the action, or %NULL on error
 */
LatticeWidgetAction *
lattice_widget_action_new_run_command(
	const gchar  *line,
	GError      **error
){
	LatticeWidgetAction *self;
	const gchar *p;

	if (!one_line(line, LATTICE_WIDGET_ACTION_TEXT_MAX))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a command must be one line");
		return NULL;
	}
	/* the name: up to the first space, [a-z0-9-]+ */
	for (p = line; *p != '\0' && *p != ' '; p++)
	{
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a command name");
			return NULL;
		}
	}
	if (p == line)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a command name");
		return NULL;
	}
	self = action_new(LATTICE_WIDGET_ACTION_RUN_COMMAND);
	self->command = g_strdup(line);
	return self;
}

/**
 * lattice_widget_action_new_plugin:
 * @id: the plugin's own name for the action (one line, at most 64 bytes)
 * @payload: (nullable): text handed back with it (one line, at most
 *   %LATTICE_WIDGET_ACTION_TEXT_MAX bytes)
 * @error: return location for a #GError, or %NULL
 *
 * An action the plugin that drew the widget handles itself: activating
 * it calls the plugin's `widget_action` hook with @id and @payload.
 *
 * Returns: (transfer full) (nullable): the action, or %NULL on error
 */
LatticeWidgetAction *
lattice_widget_action_new_plugin(
	const gchar  *id,
	const gchar  *payload,
	GError      **error
){
	LatticeWidgetAction *self;

	if (!one_line(id, 64) || (payload != NULL && payload[0] != '\0' && !one_line(payload, LATTICE_WIDGET_ACTION_TEXT_MAX)))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a plugin action needs a one-line id and payload");
		return NULL;
	}
	self = action_new(LATTICE_WIDGET_ACTION_PLUGIN);
	self->id = g_strdup(id);
	self->payload = g_strdup(payload != NULL ? payload : "");
	return self;
}

/**
 * lattice_widget_action_ref:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (transfer full): @self
 */
LatticeWidgetAction *
lattice_widget_action_ref(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	g_atomic_int_inc(&self->ref_count);
	return self;
}

/**
 * lattice_widget_action_unref:
 * @self: (transfer full): a #LatticeWidgetAction
 *
 * Drops a reference; the last one frees the action.
 */
void
lattice_widget_action_unref(
	LatticeWidgetAction *self
){
	g_return_if_fail(self != NULL);
	if (!g_atomic_int_dec_and_test(&self->ref_count))
		return;
	g_free(self->room_id);
	g_free(self->event_id);
	g_free(self->uri);
	g_free(self->command);
	g_free(self->id);
	g_free(self->payload);
	g_free(self);
}

/**
 * lattice_widget_action_get_kind:
 * @self: a #LatticeWidgetAction
 *
 * Returns: what the action does
 */
LatticeWidgetActionKind
lattice_widget_action_get_kind(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, LATTICE_WIDGET_ACTION_OPEN_ROOM);
	return self->kind;
}

/**
 * lattice_widget_action_get_room_id:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the room, for open_room and open_event
 */
const gchar *
lattice_widget_action_get_room_id(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->room_id;
}

/**
 * lattice_widget_action_get_event_id:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the message, for open_event
 */
const gchar *
lattice_widget_action_get_event_id(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->event_id;
}

/**
 * lattice_widget_action_get_uri:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the link, for open_uri
 */
const gchar *
lattice_widget_action_get_uri(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->uri;
}

/**
 * lattice_widget_action_get_command:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the command line, for run_command
 */
const gchar *
lattice_widget_action_get_command(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->command;
}

/**
 * lattice_widget_action_get_id:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the plugin's action id, for plugin
 */
const gchar *
lattice_widget_action_get_id(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->id;
}

/**
 * lattice_widget_action_get_payload:
 * @self: a #LatticeWidgetAction
 *
 * Returns: (nullable): the plugin's payload, for plugin
 */
const gchar *
lattice_widget_action_get_payload(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	return self->payload;
}

/**
 * lattice_widget_action_needs_confirmation:
 * @self: a #LatticeWidgetAction
 *
 * Whether a frontend must ask the user before carrying the action out.
 * Links do (they leave lattice for the desktop's handler, and a widget's
 * data may come from a plugin or a room's state); the rest stay inside
 * lattice and do not.
 *
 * Returns: %TRUE to ask first
 */
gboolean
lattice_widget_action_needs_confirmation(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, TRUE);
	return self->kind == LATTICE_WIDGET_ACTION_OPEN_URI;
}

/**
 * lattice_widget_action_describe:
 * @self: a #LatticeWidgetAction
 *
 * What the action does in one line, for a confirmation prompt or a
 * tooltip: "Open https://…", "Run threads", …
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_widget_action_describe(
	LatticeWidgetAction *self
){
	g_return_val_if_fail(self != NULL, NULL);
	switch (self->kind)
	{
	case LATTICE_WIDGET_ACTION_OPEN_ROOM:
		return g_strdup_printf("Open room %s", self->room_id);
	case LATTICE_WIDGET_ACTION_OPEN_EVENT:
		return g_strdup_printf("Open message %s in %s", self->event_id, self->room_id);
	case LATTICE_WIDGET_ACTION_OPEN_URI:
		return g_strdup_printf("Open %s", self->uri);
	case LATTICE_WIDGET_ACTION_RUN_COMMAND:
		return g_strdup_printf("Run %s", self->command);
	case LATTICE_WIDGET_ACTION_PLUGIN:
	default:
		return g_strdup_printf("Plugin action %s", self->id != NULL ? self->id : "");
	}
}

/**
 * lattice_widget_expand_matrix_url:
 * @url_template: a room widget's URL (`m.widget` / `im.vector.modular.widgets`
 *   state), e.g. `https://meet.example.org/$roomName?user=$matrix_user_id`
 * @values: (element-type utf8 utf8): variable names without `$` and their
 *   values (`matrix_user_id`, `matrix_room_id`, `matrix_display_name`,
 *   `matrix_widget_id`, and the widget's own `data` strings)
 * @error: return location for a #GError, or %NULL
 *
 * Fills a room widget's URL template the way Matrix clients do: each
 * `$name` found in @values becomes the value, percent-encoded, so a value
 * can never add a path, a query or another host; a `$name` not in
 * @values stays as written.  The longest known name wins
 * (`$matrix_user_id_x` is not `$matrix_user_id` + `_x` when both exist).
 * The template is untrusted (a room's state): the result must be one line
 * and an https URL with a host, else %LATTICE_ERROR_INVALID.
 *
 * Returns: (transfer full) (nullable): the URL, or %NULL on error
 */
gchar *
lattice_widget_expand_matrix_url(
	const gchar  *url_template,
	GHashTable   *values,
	GError      **error
){
	g_autoptr(GString) out = NULL;
	g_autoptr(GUri) uri = NULL;
	const gchar *p;

	if (!one_line(url_template, LATTICE_WIDGET_ACTION_URI_MAX))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a widget URL must be one line");
		return NULL;
	}
	out = g_string_new(NULL);
	for (p = url_template; *p != '\0';)
	{
		const gchar *best_value = NULL;
		gsize best_len = 0;
		gsize len;

		if (*p != '$')
		{
			g_string_append_c(out, *p++);
			continue;
		}
		/* the longest variable name at this $ that @values knows */
		for (len = 1; g_ascii_isalnum(p[len]) || p[len] == '_' || p[len] == '.'; len++)
		{
			g_autofree gchar *name = g_strndup(p + 1, len);
			const gchar *value = values != NULL ? g_hash_table_lookup(values, name) : NULL;

			if (value != NULL)
			{
				best_value = value;
				best_len = len;
			}
		}
		if (best_value == NULL)
		{
			g_string_append_c(out, *p++);
			continue;
		}
		g_string_append_uri_escaped(out, best_value, NULL, FALSE);
		p += best_len + 1;
		if (out->len > LATTICE_WIDGET_ACTION_URI_MAX)
			break;
	}
	if (out->len > LATTICE_WIDGET_ACTION_URI_MAX || !one_line(out->str, LATTICE_WIDGET_ACTION_URI_MAX) ||
	    strchr(out->str, ' ') != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the widget URL is too long or not one line");
		return NULL;
	}
	uri = g_uri_parse(out->str, G_URI_FLAGS_NONE, NULL);
	if (uri == NULL || g_strcmp0(g_uri_get_scheme(uri), "https") != 0 || g_uri_get_host(uri) == NULL ||
	    g_uri_get_host(uri)[0] == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a room widget must be an https:// URL");
		return NULL;
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}
