/* lattice-plugin.c - one plugin: its manifest, grants and state
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticePlugin is what a plugin directory's `plugin.yaml` says, after
 * strict validation, plus what lattice decided about it: the capabilities
 * granted by `plugins.grants`, its state and why, and the commands it
 * registered.  The manifest is untrusted input from a stranger's plugin:
 * it is size-capped, every key is checked, unknown keys are refused, and
 * the entry path must resolve (symlinks included) inside the plugin's
 * directory.
 */

#include "lattice.h"
#include "plugin/lattice-plugin-private.h"

#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>
#include <json-glib/json-glib.h>

/* ── enums ───────────────────────────────────────────────────────────── */

static const GEnumValue state_values[] = {
	{ LATTICE_PLUGIN_STATE_UNLOADED, "LATTICE_PLUGIN_STATE_UNLOADED", "unloaded" },
	{ LATTICE_PLUGIN_STATE_LOADED, "LATTICE_PLUGIN_STATE_LOADED", "loaded" },
	{ LATTICE_PLUGIN_STATE_DISABLED, "LATTICE_PLUGIN_STATE_DISABLED", "disabled" },
	{ LATTICE_PLUGIN_STATE_FAILED, "LATTICE_PLUGIN_STATE_FAILED", "failed" },
	{ 0, NULL, NULL }
};

/**
 * lattice_plugin_state_get_type:
 *
 * Returns: the #GType of #LatticePluginState
 */
GType
lattice_plugin_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticePluginState"),
		                                              state_values));
	return (GType)id;
}

static const GEnumValue setting_type_values[] = {
	{ LATTICE_PLUGIN_SETTING_TEXT, "LATTICE_PLUGIN_SETTING_TEXT", "text" },
	{ LATTICE_PLUGIN_SETTING_CHOICE, "LATTICE_PLUGIN_SETTING_CHOICE", "choice" },
	{ LATTICE_PLUGIN_SETTING_TOGGLE, "LATTICE_PLUGIN_SETTING_TOGGLE", "toggle" },
	{ LATTICE_PLUGIN_SETTING_SECRET, "LATTICE_PLUGIN_SETTING_SECRET", "secret" },
	{ 0, NULL, NULL }
};

/**
 * lattice_plugin_setting_type_get_type:
 *
 * Returns: the #GType of #LatticePluginSettingType
 */
GType
lattice_plugin_setting_type_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticePluginSettingType"),
		                                              setting_type_values));
	return (GType)id;
}

static const GEnumValue hook_values[] = {
	{ LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED, "LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED", "message-received" },
	{ LATTICE_PLUGIN_HOOK_BEFORE_SEND, "LATTICE_PLUGIN_HOOK_BEFORE_SEND", "before-send" },
	{ LATTICE_PLUGIN_HOOK_COMMAND, "LATTICE_PLUGIN_HOOK_COMMAND", "command" },
	{ LATTICE_PLUGIN_HOOK_ROOM_OPENED, "LATTICE_PLUGIN_HOOK_ROOM_OPENED", "room-opened" },
	{ LATTICE_PLUGIN_HOOK_TIMER, "LATTICE_PLUGIN_HOOK_TIMER", "timer" },
	{ LATTICE_PLUGIN_HOOK_HTTP_RESPONSE, "LATTICE_PLUGIN_HOOK_HTTP_RESPONSE", "http-response" },
	{ LATTICE_PLUGIN_HOOK_FILE_RESULT, "LATTICE_PLUGIN_HOOK_FILE_RESULT", "file-result" },
	{ LATTICE_PLUGIN_HOOK_WIDGET, "LATTICE_PLUGIN_HOOK_WIDGET", "widget" },
	{ LATTICE_PLUGIN_HOOK_WIDGET_ACTION, "LATTICE_PLUGIN_HOOK_WIDGET_ACTION", "widget-action" },
	{ LATTICE_PLUGIN_HOOK_MEDIA_MORE, "LATTICE_PLUGIN_HOOK_MEDIA_MORE", "media-more" },
	{ LATTICE_PLUGIN_HOOK_CHOICE, "LATTICE_PLUGIN_HOOK_CHOICE", "choice" },
	{ 0, NULL, NULL }
};

/**
 * lattice_plugin_hook_get_type:
 *
 * Returns: the #GType of #LatticePluginHook
 */
GType
lattice_plugin_hook_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticePluginHook"),
		                                              hook_values));
	return (GType)id;
}

/* hook names as manifests spell them, and the plugin function each calls */
static const struct
{
	const gchar *name;
	const gchar *function;
} hook_names[] = {
	{ "message_received", "on_message_received" },
	{ "before_send", "on_before_send" },
	{ "command", "on_command" },
	{ "room_opened", "on_room_opened" },
	{ "timer", "on_timer" },
	{ "http_response", "on_http_response" },
	{ "file_result", "on_file_result" },
	{ "widget", "on_widget" },
	{ "widget_action", "on_widget_action" },
	{ "media_more", "on_media_more" },
	{ "choice", "on_choice" },
};

/**
 * lattice_plugin_hook_to_string:
 * @hook: a #LatticePluginHook
 *
 * Returns: (transfer none): the hook's manifest name ("before_send")
 */
const gchar *
lattice_plugin_hook_to_string(
	LatticePluginHook hook
){
	if ((guint)hook >= G_N_ELEMENTS(hook_names))
		return "unknown";
	return hook_names[hook].name;
}

/**
 * lattice_plugin_hook_get_function:
 * @hook: a #LatticePluginHook
 *
 * Returns: (transfer none): the plugin function the hook calls
 *   ("on_before_send")
 */
const gchar *
lattice_plugin_hook_get_function(
	LatticePluginHook hook
){
	if ((guint)hook >= G_N_ELEMENTS(hook_names))
		return "on_unknown";
	return hook_names[hook].function;
}

/**
 * lattice_plugin_hook_from_string:
 * @name: a hook name, `message_received` or `message-received`
 * @hook: (out): the hook
 *
 * Returns: %TRUE if @name is a known hook
 */
gboolean
lattice_plugin_hook_from_string(
	const gchar       *name,
	LatticePluginHook *hook
){
	g_autofree gchar *norm = NULL;
	guint i;

	if (name == NULL)
		return FALSE;
	norm = g_strdelimit(g_strdup(name), "-", '_');
	for (i = 0; i < G_N_ELEMENTS(hook_names); i++)
	{
		if (strcmp(norm, hook_names[i].name) == 0)
		{
			if (hook != NULL)
				*hook = (LatticePluginHook)i;
			return TRUE;
		}
	}
	return FALSE;
}

static const gchar * const known_capabilities[] = {
	"read_messages", "send_messages", "notify", "storage", "network", "commands", "files", "widgets", "media",
	"choices", NULL
};

/**
 * lattice_plugin_capability_is_known:
 * @capability: a capability name
 *
 * The capabilities are `read_messages`, `send_messages`, `notify`,
 * `storage`, `network`, `commands`, `files`, `widgets`, `media` and
 * `choices`.
 * `network` and `files` are scoped: the manifest lists the origins and
 * paths they reach; `media` reaches only what `network` does.
 *
 * Returns: %TRUE if @capability is one lattice knows
 */
gboolean
lattice_plugin_capability_is_known(
	const gchar *capability
){
	return capability != NULL && g_strv_contains(known_capabilities, capability);
}

/* ── the object ──────────────────────────────────────────────────────── */

/**
 * LatticePlugin:
 *
 * One plugin: its validated manifest, the capabilities granted to it,
 * its state and the commands it registered.
 */
struct _LatticePlugin
{
	GObject               parent_instance;

	gchar                *id;
	gchar                *name;
	gchar                *version;
	gchar                *description;
	gchar                *runtime_name;
	gchar                *suite;      /* (nullable) the suite its shared settings belong to */
	GStrv                 modules;    /* Tallow: extra modules (resolved paths) it imports */
	gchar                *dir;        /* resolved (realpath) */
	gchar                *entry_path; /* resolved, inside dir */
	GStrv                 requested;
	GStrv                 granted;
	GPtrArray            *file_scopes;     /* LatticePluginFileScope*: the manifest's files: */
	GStrv                 network_origins; /* the manifest's network: ("https://host[:port]") */
	GPtrArray            *settings;   /* PluginSetting*: the manifest's settings:, in order */
	GHashTable           *setting_values; /* key -> value the user set (plugins.settings) */
	GPtrArray            *widget_types;   /* LatticeWidgetType: the manifest's widgets: */
	guint                 hooks;      /* bit per LatticePluginHook */

	LatticePluginState    state;
	gchar                *reason;

	LatticePluginRuntime *runtime;
	LatticePluginManager *manager;    /* weak */
	GPtrArray            *commands;

	/* per-call context (lattice_plugin_begin_call) */
	gint                  call_hook;
	gchar                *call_room;  /* the room of the /command running now (media pickers) */
	gboolean              registering;
	guint                 sends;
	guint                 effects;      /* queued by this call (not messages) ... */
	gsize                 effect_bytes; /* ... and their text */
	gboolean              vetoed;
	gchar                *veto_reason;

	/* the `storage` capability's store, read off the main loop before the
	 * plugin loads (lattice_plugin_set_storage_internal); NULL with
	 * storage_error when it could not be read */
	JsonObject           *storage;
	GError               *storage_error;
};

G_DEFINE_FINAL_TYPE(LatticePlugin, lattice_plugin, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ID,
	PROP_NAME,
	PROP_VERSION,
	PROP_DESCRIPTION,
	PROP_RUNTIME,
	PROP_DIR,
	PROP_STATE,
	PROP_STATE_REASON,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_plugin_dispose(
	GObject *object
){
	LatticePlugin *self;

	self = LATTICE_PLUGIN(object);
	if (self->runtime != NULL)
		lattice_plugin_runtime_unload(self->runtime);
	g_clear_object(&self->runtime);
	if (self->manager != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->manager), (gpointer *)&self->manager);
	self->manager = NULL;
	G_OBJECT_CLASS(lattice_plugin_parent_class)->dispose(object);
}

static void
lattice_plugin_finalize(
	GObject *object
){
	LatticePlugin *self;

	self = LATTICE_PLUGIN(object);
	g_free(self->id);
	g_free(self->name);
	g_free(self->version);
	g_free(self->description);
	g_free(self->runtime_name);
	g_free(self->suite);
	g_strfreev(self->modules);
	g_free(self->dir);
	g_free(self->entry_path);
	g_strfreev(self->requested);
	g_strfreev(self->granted);
	g_clear_pointer(&self->file_scopes, g_ptr_array_unref);
	g_strfreev(self->network_origins);
	g_clear_pointer(&self->settings, g_ptr_array_unref);
	g_clear_pointer(&self->setting_values, g_hash_table_unref);
	g_clear_pointer(&self->widget_types, g_ptr_array_unref);
	g_free(self->reason);
	g_free(self->veto_reason);
	g_free(self->call_room);
	g_clear_pointer(&self->storage, json_object_unref);
	g_clear_error(&self->storage_error);
	g_ptr_array_unref(self->commands);
	G_OBJECT_CLASS(lattice_plugin_parent_class)->finalize(object);
}

static void
lattice_plugin_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticePlugin *self;

	self = LATTICE_PLUGIN(object);
	switch (prop_id)
	{
	case PROP_ID:
		g_value_set_string(value, self->id);
		break;
	case PROP_NAME:
		g_value_set_string(value, self->name);
		break;
	case PROP_VERSION:
		g_value_set_string(value, self->version);
		break;
	case PROP_DESCRIPTION:
		g_value_set_string(value, self->description);
		break;
	case PROP_RUNTIME:
		g_value_set_string(value, self->runtime_name);
		break;
	case PROP_DIR:
		g_value_set_string(value, self->dir);
		break;
	case PROP_STATE:
		g_value_set_enum(value, self->state);
		break;
	case PROP_STATE_REASON:
		g_value_set_string(value, self->reason);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_plugin_class_init(
	LatticePluginClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_plugin_dispose;
	object_class->finalize = lattice_plugin_finalize;
	object_class->get_property = lattice_plugin_get_property;

	/**
	 * LatticePlugin:id:
	 *
	 * The plugin's id from its manifest (`[a-z0-9-]`, 1 to 64 characters).
	 */
	props[PROP_ID] = g_param_spec_string("id", NULL, NULL, NULL,
	                                     G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:name:
	 *
	 * The human-readable name (the id when the manifest has none).
	 */
	props[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:version:
	 *
	 * The plugin's own version string.
	 */
	props[PROP_VERSION] = g_param_spec_string("version", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:description:
	 *
	 * What the plugin does, from its manifest (may be empty).
	 */
	props[PROP_DESCRIPTION] = g_param_spec_string("description", NULL, NULL, NULL,
	                                              G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:runtime:
	 *
	 * `lua` or `tallow`.
	 */
	props[PROP_RUNTIME] = g_param_spec_string("runtime", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:dir:
	 *
	 * The plugin's directory, symlinks resolved.
	 */
	props[PROP_DIR] = g_param_spec_string("dir", NULL, NULL, NULL,
	                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:state:
	 *
	 * Where the plugin is in its life.
	 */
	props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, LATTICE_TYPE_PLUGIN_STATE,
	                                      LATTICE_PLUGIN_STATE_UNLOADED,
	                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticePlugin:state-reason:
	 *
	 * Why the plugin is disabled or failed; %NULL otherwise.
	 */
	props[PROP_STATE_REASON] = g_param_spec_string("state-reason", NULL, NULL, NULL,
	                                               G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_plugin_init(
	LatticePlugin *self
){
	self->commands = g_ptr_array_new_with_free_func(g_free);
	self->granted = g_new0(gchar *, 1);
	self->call_hook = -1;
	self->widget_types = g_ptr_array_new_with_free_func(g_object_unref);
}

/* ── manifest parsing ────────────────────────────────────────────────── */

/**
 * lattice_plugin_validate_id:
 * @id: a plugin id
 * @error: return location for a #GError
 *
 * A plugin id is 1 to 64 characters of `a-z`, `0-9` and `-`: it is used
 * in `plugins.grants`, `plugins.disabled` and as a file name for the
 * plugin's storage, so nothing else is allowed.
 *
 * Returns: %TRUE if @id is valid
 */
gboolean
lattice_plugin_validate_id(
	const gchar  *id,
	GError      **error
){
	gsize len;
	gsize i;

	len = id != NULL ? strlen(id) : 0;
	if (len == 0 || len > 64)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "plugin id must be 1 to 64 characters");
		return FALSE;
	}
	for (i = 0; i < len; i++)
	{
		gchar c = id[i];

		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-'))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "plugin id may only contain a-z, 0-9 and '-'");
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * manifest_string:
 *
 * A scalar member as validated text: UTF-8, no control characters, at most
 * @max bytes.  Missing members yield NULL without error when !required.
 */
static gboolean
manifest_string(
	YamlMapping  *map,
	const gchar  *key,
	gboolean      required,
	gsize         max,
	gchar       **out,
	GError      **error
){
	YamlNode *node;
	const gchar *text;
	const gchar *p;

	*out = NULL;
	node = yaml_mapping_get_member(map, key);
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
	{
		if (!required)
			return TRUE;
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"%s\" is required", key);
		return FALSE;
	}
	if (yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"%s\" must be a string", key);
		return FALSE;
	}
	text = yaml_node_get_scalar(node);
	if (text == NULL || strlen(text) > max || !g_utf8_validate(text, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: \"%s\" must be UTF-8 text of at most %" G_GSIZE_FORMAT " bytes", key, max);
		return FALSE;
	}
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (g_unichar_iscntrl(g_utf8_get_char(p)))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: \"%s\" contains control characters", key);
			return FALSE;
		}
	}
	*out = g_strdup(text);
	return TRUE;
}

/*
 * manifest_list:
 *
 * A sequence of scalars (or a missing/null member: an empty list).
 */
static gboolean
manifest_list(
	YamlMapping  *map,
	const gchar  *key,
	GPtrArray    *out,
	GError      **error
){
	YamlNode *node;
	YamlSequence *seq;
	guint i;

	node = yaml_mapping_get_member(map, key);
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"%s\" must be a list", key);
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	if (yaml_sequence_get_length(seq) > 32)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"%s\" is too long", key);
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *item = yaml_sequence_get_element(seq, i);
		const gchar *text;

		if (item == NULL || yaml_node_get_node_type(item) != YAML_NODE_SCALAR)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: \"%s\" must be a list of strings", key);
			return FALSE;
		}
		text = yaml_node_get_scalar(item);
		g_ptr_array_add(out, g_strdup(text != NULL ? text : ""));
	}
	return TRUE;
}

static const gchar * const manifest_keys[] = {
	"id", "name", "version", "description", "runtime", "entry", "capabilities", "hooks", "files", "network",
	"settings", "suite", "modules", "widgets", NULL
};

/* ── settings ────────────────────────────────────────────────────────── */

/* one entry of the manifest's settings: list */
typedef struct
{
	gchar                    *key;
	LatticePluginSettingType  type;
	gchar                    *label;
	gchar                    *description;
	gchar                    *placeholder;
	gchar                    *def;          /* (nullable) the default value */
	GStrv                     choices;      /* CHOICE: the values offered */
	gboolean                  origin;       /* TEXT: the value is a site the plugin reaches */
	gboolean                  shared;       /* stored once for the plugin's suite */
	gchar                    *for_key;      /* SECRET: the origin setting whose site gets it */
	gchar                    *header;       /* SECRET: the request header (Authorization) */
	gchar                    *scheme;       /* SECRET: before the value in it ("Bearer"; "" none) */
	gchar                    *as;           /* SECRET: "header", "query:NAME" or "path" */
} PluginSetting;

static void
plugin_setting_free(
	gpointer data
){
	PluginSetting *s = data;

	g_free(s->key);
	g_free(s->label);
	g_free(s->description);
	g_free(s->placeholder);
	g_free(s->def);
	g_strfreev(s->choices);
	g_free(s->for_key);
	g_free(s->header);
	g_free(s->scheme);
	g_free(s->as);
	g_free(s);
}

static const gchar * const setting_keys[] = {
	"key", "type", "label", "description", "placeholder", "default", "choices", "origin", "shared", "for",
	"header", "scheme", "as", NULL
};

static PluginSetting *
find_setting(
	LatticePlugin *self,
	const gchar   *key
){
	guint i;

	for (i = 0; key != NULL && self->settings != NULL && i < self->settings->len; i++)
	{
		PluginSetting *s = g_ptr_array_index(self->settings, i);

		if (strcmp(s->key, key) == 0)
			return s;
	}
	return NULL;
}

/* a setting key: [a-z0-9_]{1,32} */
static gboolean
setting_key_ok(
	const gchar *key
){
	const gchar *p;

	if (key == NULL || *key == '\0' || strlen(key) > 32)
		return FALSE;
	for (p = key; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_')
			return FALSE;
	return TRUE;
}

/*
 * check_value:
 *
 * @value for @s: a toggle "true" or "false"; a choice one of the choices;
 * text UTF-8 without control characters, at most
 * LATTICE_PLUGIN_SETTING_MAX_BYTES; an origin setting an https origin
 * (normalized to "https://host[:port]") or empty (not set).  @normalized
 * gets the value to keep.
 */
static gboolean
check_value(
	PluginSetting  *s,
	const gchar    *value,
	gchar         **normalized,
	GError        **error
){
	const gchar *p;

	if (value == NULL)
		value = "";
	switch (s->type)
	{
	case LATTICE_PLUGIN_SETTING_TOGGLE:
		if (strcmp(value, "true") != 0 && strcmp(value, "false") != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is on or off (true or false)", s->key);
			return FALSE;
		}
		break;
	case LATTICE_PLUGIN_SETTING_SECRET:
		/* the configuration only says whether one is saved */
		if (*value != '\0' && strcmp(value, LATTICE_PLUGIN_SECRET_SAVED) != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			            "%s is a secret: lattice_plugin_manager_set_secret_async() keeps it", s->key);
			return FALSE;
		}
		break;
	case LATTICE_PLUGIN_SETTING_CHOICE:
		if (s->choices == NULL || !g_strv_contains((const gchar * const *)s->choices, value))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s must be one of its choices", s->key);
			return FALSE;
		}
		break;
	case LATTICE_PLUGIN_SETTING_TEXT:
	default:
		if (strlen(value) > LATTICE_PLUGIN_SETTING_MAX_BYTES || !g_utf8_validate(value, -1, NULL))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is at most %d bytes of UTF-8 text",
			            s->key, LATTICE_PLUGIN_SETTING_MAX_BYTES);
			return FALSE;
		}
		for (p = value; *p != '\0'; p = g_utf8_next_char(p))
		{
			if (g_unichar_iscntrl(g_utf8_get_char(p)))
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is one line of text", s->key);
				return FALSE;
			}
		}
		if (s->origin && *value != '\0')
		{
			g_autofree gchar *stripped = g_strdup(value);
			gchar *origin;

			/* a trailing "/" is forgiven: https://host/ is https://host */
			g_strstrip(stripped);
			origin = lattice_plugin_origin_from_url(stripped, TRUE);
			if (origin == NULL)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
				            "%s must be a site as https://host, or http://localhost:port for one on this "
				            "computer (no path, no user name)", s->key);
				return FALSE;
			}
			if (normalized != NULL)
				*normalized = origin;
			else
				g_free(origin);
			return TRUE;
		}
		break;
	}
	if (normalized != NULL)
		*normalized = g_strdup(value);
	return TRUE;
}

/* a scalar member of a settings: entry (NULL when missing) */
static gboolean
setting_string(
	YamlMapping  *map,
	const gchar  *key,
	gboolean      required,
	gsize         max,
	gchar       **out,
	const gchar  *where,
	GError      **error
){
	g_autoptr(GError) local = NULL;

	if (manifest_string(map, key, required, max, out, &local))
		return TRUE;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: %s", where, local->message);
	return FALSE;
}

/* a header name: letters, digits and dashes, not one that would change
 * what the request is (its host, length, cookies, connection) */
static gboolean
header_name_ok(
	const gchar *name
){
	static const gchar * const refused[] = {
		"host", "content-length", "content-type", "transfer-encoding", "connection", "cookie", "upgrade",
		"proxy-authorization", "te", "trailer", "expect", NULL
	};
	g_autofree gchar *lower = NULL;
	const gchar *p;

	if (name == NULL || *name == '\0' || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-')
			return FALSE;
	lower = g_ascii_strdown(name, -1);
	return !g_strv_contains(refused, lower);
}

/* a query parameter name a secret may go in: [A-Za-z0-9_-]{1,32} */
static gboolean
setting_query_name_ok(
	const gchar *name
){
	const gchar *p;

	if (name == NULL || *name == '\0' || strlen(name) > 32)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			return FALSE;
	return TRUE;
}

/*
 * setting_secret_ok:
 *
 * A secret setting's own members: `for` (required: an origin setting's
 * key, checked once every setting is read), `header` (Authorization by
 * default) and `scheme` (Bearer by default; "" sends the value alone),
 * or `as` (`header`, the default; `query:NAME`: a query parameter;
 * `path`: in place of the URL's `{key}` path segment);
 * no default and no choices.  Other types may not have them.
 */
static gboolean
setting_secret_ok(
	PluginSetting  *s,
	const gchar    *where,
	GError        **error
){
	const gchar *p;

	if (s->type != LATTICE_PLUGIN_SETTING_SECRET)
	{
		if (s->for_key != NULL || s->header != NULL || s->scheme != NULL || s->as != NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: for, header, scheme and as belong to a secret", where);
			return FALSE;
		}
		return TRUE;
	}
	/* where the value goes: a header (the default), a query parameter or
	 * the URL's {key} path segment; header and scheme only for a header */
	if (s->as == NULL)
		s->as = g_strdup("header");
	if (g_str_has_prefix(s->as, "query:"))
	{
		if (!setting_query_name_ok(s->as + strlen("query:")) || s->header != NULL || s->scheme != NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: as: query:NAME takes a name of letters, digits, - and _ "
			            "(at most 32), and no header or scheme", where);
			return FALSE;
		}
	}
	else if (strcmp(s->as, "path") == 0)
	{
		if (s->header != NULL || s->scheme != NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: as: path takes no header or scheme", where);
			return FALSE;
		}
	}
	else if (strcmp(s->as, "header") != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: settings: %s: as: is header, query:NAME or path", where);
		return FALSE;
	}
	if (s->for_key == NULL || s->def != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: settings: %s: a secret needs for: (its site's setting) and has no default", where);
		return FALSE;
	}
	if (s->header == NULL)
		s->header = g_strdup("Authorization");
	if (s->scheme == NULL)
		s->scheme = g_strdup("Bearer");
	if (!header_name_ok(s->header))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: header \"%s\" cannot be used",
		            where, s->header);
		return FALSE;
	}
	for (p = s->scheme; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: scheme is letters, digits and dashes", where);
			return FALSE;
		}
	return TRUE;
}

/*
 * manifest_settings:
 *
 * The manifest's settings: list: at most LATTICE_PLUGIN_MAX_SETTINGS
 * mappings, each with a unique key, a type (text, choice, toggle), a
 * label, and optionally a description, placeholder (text), default
 * (checked like a value), choices (choice: 2 to 16) and origin (text:
 * the value is a site the network capability reaches).
 */
static gboolean
manifest_settings(
	LatticePlugin  *self,
	YamlMapping    *map,
	GError        **error
){
	YamlNode *node;
	YamlSequence *seq;
	guint i;

	self->settings = g_ptr_array_new_with_free_func(plugin_setting_free);
	self->setting_values = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	node = yaml_mapping_get_member(map, "settings");
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"settings\" must be a list");
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	if (yaml_sequence_get_length(seq) > LATTICE_PLUGIN_MAX_SETTINGS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: at most %d settings",
		            LATTICE_PLUGIN_MAX_SETTINGS);
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *item = yaml_sequence_get_element(seq, i);
		YamlMapping *entry;
		PluginSetting *s;
		g_autofree gchar *type = NULL;
		g_autofree gchar *origin = NULL;
		g_autofree gchar *shared = NULL;
		g_autofree gchar *where = g_strdup_printf("entry %u", i + 1);
		g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func(g_free);
		guint k;

		if (item == NULL || yaml_node_get_node_type(item) != YAML_NODE_MAPPING)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s is not a mapping", where);
			return FALSE;
		}
		entry = yaml_node_get_mapping(item);
		for (k = 0; k < yaml_mapping_get_size(entry); k++)
		{
			const gchar *key = yaml_mapping_get_key(entry, k);

			if (key == NULL || !g_strv_contains(setting_keys, key))
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: unknown key \"%s\"",
				            where, key != NULL ? key : "");
				return FALSE;
			}
		}
		s = g_new0(PluginSetting, 1);
		g_ptr_array_add(self->settings, s);
		if (!setting_string(entry, "key", TRUE, 32, &s->key, where, error))
			return FALSE;
		if (!setting_key_ok(s->key))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: key \"%s\" must be [a-z0-9_]{1,32}", s->key);
			return FALSE;
		}
		if (find_setting(self, s->key) != s)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: key \"%s\" listed twice",
			            s->key);
			return FALSE;
		}
		g_free(where);
		where = g_strdup(s->key);
		if (!setting_string(entry, "type", TRUE, 16, &type, where, error) ||
		    !setting_string(entry, "label", TRUE, 128, &s->label, where, error) ||
		    !setting_string(entry, "description", FALSE, 512, &s->description, where, error) ||
		    !setting_string(entry, "placeholder", FALSE, 256, &s->placeholder, where, error) ||
		    !setting_string(entry, "default", FALSE, LATTICE_PLUGIN_SETTING_MAX_BYTES, &s->def, where, error) ||
		    !setting_string(entry, "origin", FALSE, 8, &origin, where, error) ||
		    !setting_string(entry, "shared", FALSE, 8, &shared, where, error) ||
		    !setting_string(entry, "for", FALSE, 32, &s->for_key, where, error) ||
		    !setting_string(entry, "header", FALSE, 64, &s->header, where, error) ||
		    !setting_string(entry, "scheme", FALSE, 32, &s->scheme, where, error) ||
		    !setting_string(entry, "as", FALSE, 48, &s->as, where, error) ||
		    !manifest_list(entry, "choices", choices, error))
			return FALSE;
		if (strcmp(type, "text") == 0)
			s->type = LATTICE_PLUGIN_SETTING_TEXT;
		else if (strcmp(type, "choice") == 0)
			s->type = LATTICE_PLUGIN_SETTING_CHOICE;
		else if (strcmp(type, "toggle") == 0)
			s->type = LATTICE_PLUGIN_SETTING_TOGGLE;
		else if (strcmp(type, "secret") == 0)
			s->type = LATTICE_PLUGIN_SETTING_SECRET;
		else
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: type \"%s\" (text, choice, toggle or secret)", where, type);
			return FALSE;
		}
		if (shared != NULL && strcmp(shared, "true") != 0 && strcmp(shared, "false") != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: shared is true or false",
			            where);
			return FALSE;
		}
		s->shared = g_strcmp0(shared, "true") == 0;
		if (!setting_secret_ok(s, where, error))
			return FALSE;
		if (origin != NULL && strcmp(origin, "true") != 0 && strcmp(origin, "false") != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: origin is true or false",
			            where);
			return FALSE;
		}
		s->origin = g_strcmp0(origin, "true") == 0;
		if (s->origin && s->type != LATTICE_PLUGIN_SETTING_TEXT)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: only text can be an origin",
			            where);
			return FALSE;
		}
		if (s->placeholder != NULL && s->type != LATTICE_PLUGIN_SETTING_TEXT)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: only text has a placeholder",
			            where);
			return FALSE;
		}
		if ((s->type == LATTICE_PLUGIN_SETTING_CHOICE) != (choices->len > 0))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: a choice needs choices: (and only a choice has them)", where);
			return FALSE;
		}
		if (s->type == LATTICE_PLUGIN_SETTING_CHOICE)
		{
			if (choices->len < 2 || choices->len > 16)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: 2 to 16 choices", where);
				return FALSE;
			}
			for (k = 0; k < choices->len; k++)
			{
				const gchar *c = g_ptr_array_index(choices, k);
				const gchar *q;

				if (*c == '\0' || strlen(c) > 128 || !g_utf8_validate(c, -1, NULL))
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
					            "manifest: settings: %s: a choice is 1 to 128 bytes of UTF-8", where);
					return FALSE;
				}
				for (q = c; *q != '\0'; q = g_utf8_next_char(q))
					if (g_unichar_iscntrl(g_utf8_get_char(q)))
					{
						g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
						            "manifest: settings: %s: a choice contains control characters", where);
						return FALSE;
					}
			}
			g_ptr_array_add(choices, NULL);
			s->choices = (GStrv)g_ptr_array_free(g_steal_pointer(&choices), FALSE);
		}
		/* a toggle defaults to off; a choice to its first choice */
		if (s->def == NULL && s->type == LATTICE_PLUGIN_SETTING_TOGGLE)
			s->def = g_strdup("false");
		if (s->def == NULL && s->type == LATTICE_PLUGIN_SETTING_CHOICE)
			s->def = g_strdup(s->choices[0]);
		if (s->def != NULL)
		{
			g_autoptr(GError) local = NULL;
			gchar *norm = NULL;

			if (!check_value(s, s->def, &norm, &local))
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: settings: %s: default: %s", where,
				            local->message);
				return FALSE;
			}
			g_free(s->def);
			s->def = norm;
		}
	}
	return TRUE;
}

/* the sites a setting adds to the network scope: set origin values */
static void
add_setting_origins(
	LatticePlugin *self,
	GStrvBuilder  *builder,
	GPtrArray     *seen
){
	guint i;

	for (i = 0; self->settings != NULL && i < self->settings->len; i++)
	{
		PluginSetting *s = g_ptr_array_index(self->settings, i);
		const gchar *value;

		if (!s->origin)
			continue;
		value = lattice_plugin_get_setting(self, s->key);
		if (value == NULL || *value == '\0' || g_ptr_array_find_with_equal_func(seen, value, g_str_equal, NULL))
			continue;
		g_ptr_array_add(seen, (gpointer)value);
		g_strv_builder_add(builder, value);
	}
}

/* the manifest's network: list and the sites its origin settings hold */
static gchar **
effective_origins(
	LatticePlugin *self
){
	g_autoptr(GPtrArray) seen = g_ptr_array_new();
	GStrvBuilder *builder;
	gchar **out;
	guint i;

	builder = g_strv_builder_new();
	for (i = 0; self->network_origins != NULL && self->network_origins[i] != NULL; i++)
	{
		g_ptr_array_add(seen, self->network_origins[i]);
		g_strv_builder_add(builder, self->network_origins[i]);
	}
	add_setting_origins(self, builder, seen);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/* whether a setting names a site (so the network capability may have
 * no network: list of its own) */
static gboolean
has_origin_setting(
	LatticePlugin *self
){
	guint i;

	for (i = 0; self->settings != NULL && i < self->settings->len; i++)
		if (((PluginSetting *)g_ptr_array_index(self->settings, i))->origin)
			return TRUE;
	return FALSE;
}

static void
file_scope_free(
	gpointer data
){
	LatticePluginFileScope *scope = data;

	g_free(scope->path);
	g_free(scope);
}

/*
 * lattice_plugin_normalize_path_internal:
 *
 * A path as a manifest's files: entry or a plugin's file call gives it ("~/notes" or "/srv/x") made
 * absolute ("~" is the home directory), with no "." or ".." component,
 * no repeated or trailing "/", and never "/" itself.  Lexical only: the
 * file system is looked at when a plugin uses the path (off the main
 * loop), where symlinks are resolved.
 */
gchar *
lattice_plugin_normalize_path_internal(
	const gchar  *path,
	GError      **error
){
	g_autofree gchar *expanded = NULL;
	g_auto(GStrv) parts = NULL;
	g_autoptr(GString) out = NULL;
	guint i;

	if (strcmp(path, "~") == 0)
		expanded = g_strdup(g_get_home_dir());
	else if (g_str_has_prefix(path, "~/"))
		expanded = g_build_filename(g_get_home_dir(), path + 2, NULL);
	else if (path[0] == '/')
		expanded = g_strdup(path);
	else
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "\"%s\" must be absolute or start with ~/", path);
		return NULL;
	}
	parts = g_strsplit(expanded, "/", -1);
	out = g_string_new(NULL);
	for (i = 0; parts[i] != NULL; i++)
	{
		if (*parts[i] == '\0')
			continue;
		if (strcmp(parts[i], ".") == 0 || strcmp(parts[i], "..") == 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "\"%s\" may not contain . or ..", path);
			return NULL;
		}
		g_string_append_c(out, '/');
		g_string_append(out, parts[i]);
	}
	if (out->len == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the whole file system (/) is never reachable");
		return NULL;
	}
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/*
 * manifest_files:
 *
 * files: a list of { path: ..., access: read|write } (write includes
 * read), at most 16.
 */
static gboolean
manifest_files(
	LatticePlugin  *self,
	YamlMapping    *map,
	GError        **error
){
	YamlNode *node;
	YamlSequence *seq;
	guint i;

	self->file_scopes = g_ptr_array_new_with_free_func(file_scope_free);
	node = yaml_mapping_get_member(map, "files");
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"files\" must be a list");
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	if (yaml_sequence_get_length(seq) > LATTICE_PLUGIN_MAX_SCOPES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: at most %d files: entries",
		            LATTICE_PLUGIN_MAX_SCOPES);
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *item = yaml_sequence_get_element(seq, i);
		g_autofree gchar *path = NULL;
		g_autofree gchar *access = NULL;
		LatticePluginFileScope *scope;
		YamlMapping *entry;
		guint k;

		if (item == NULL || yaml_node_get_node_type(item) != YAML_NODE_MAPPING)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			                    "manifest: each files: entry is { path: ..., access: read|write }");
			return FALSE;
		}
		entry = yaml_node_get_mapping(item);
		for (k = 0; k < yaml_mapping_get_size(entry); k++)
		{
			const gchar *key = yaml_mapping_get_key(entry, k);

			if (g_strcmp0(key, "path") != 0 && g_strcmp0(key, "access") != 0)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: files: unknown key \"%s\"",
				            key != NULL ? key : "");
				return FALSE;
			}
		}
		if (!manifest_string(entry, "path", TRUE, 1024, &path, error) ||
		    !manifest_string(entry, "access", FALSE, 16, &access, error))
			return FALSE;
		if (access != NULL && strcmp(access, "read") != 0 && strcmp(access, "write") != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: files: access is read or write, not \"%s\"", access);
			return FALSE;
		}
		scope = g_new0(LatticePluginFileScope, 1);
		{
			g_autoptr(GError) local = NULL;

			scope->path = lattice_plugin_normalize_path_internal(path, &local);
			if (scope->path == NULL)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: files: %s", local->message);
				file_scope_free(scope);
				return FALSE;
			}
		}
		scope->write = access != NULL && strcmp(access, "write") == 0;
		g_ptr_array_add(self->file_scopes, scope);
	}
	return TRUE;
}

/*
 * manifest_network:
 *
 * network: the origins the plugin may reach, each "https://host" or
 * "https://host:port" (no path, query or credentials), at most 16.
 */
static gboolean
manifest_network(
	LatticePlugin  *self,
	YamlMapping    *map,
	GError        **error
){
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(g_free);
	GStrvBuilder *builder;
	guint i;

	if (!manifest_list(map, "network", list, error))
		return FALSE;
	if (list->len > LATTICE_PLUGIN_MAX_SCOPES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: at most %d network: origins",
		            LATTICE_PLUGIN_MAX_SCOPES);
		return FALSE;
	}
	builder = g_strv_builder_new();
	for (i = 0; i < list->len; i++)
	{
		g_autofree gchar *origin = lattice_plugin_origin_from_url(g_ptr_array_index(list, i), TRUE);

		if (origin == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: network: \"%s\" is not https://host[:port]",
			            (const gchar *)g_ptr_array_index(list, i));
			g_strv_builder_unref(builder);
			return FALSE;
		}
		g_strv_builder_add(builder, origin);
	}
	self->network_origins = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return TRUE;
}

/*
 * lattice_plugin_origin_from_url:
 * @url: a URL
 * @bare: the URL must be an origin alone (a manifest entry), with no
 *   path but "/", no query or fragment
 *
 * The origin of an https:// URL without credentials: "https://host" or
 * "https://host:port", the host in lower case.
 *
 * Returns: (transfer full) (nullable): the origin, or %NULL
 */
gchar *
lattice_plugin_origin_from_url(
	const gchar *url,
	gboolean     bare
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *host = NULL;
	const gchar *path;

	if (url == NULL || strlen(url) > 2048)
		return NULL;
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	if (uri == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0' ||
	    g_uri_get_userinfo(uri) != NULL)
		return NULL;
	host = g_ascii_strdown(g_uri_get_host(uri), -1);
	/* https anywhere; plain http only to this computer (a local server:
	 * nothing it is sent crosses a network) */
	if (g_strcmp0(g_uri_get_scheme(uri), "http") == 0)
	{
		if (!lattice_plugin_host_is_loopback(host))
			return NULL;
	}
	else if (g_strcmp0(g_uri_get_scheme(uri), "https") != 0)
		return NULL;
	path = g_uri_get_path(uri);
	if (bare && ((path != NULL && *path != '\0' && strcmp(path, "/") != 0) || g_uri_get_query(uri) != NULL ||
	             g_uri_get_fragment(uri) != NULL))
		return NULL;
	if (g_strcmp0(g_uri_get_scheme(uri), "http") == 0)
		return g_uri_get_port(uri) > 0 && g_uri_get_port(uri) != 80
		       ? g_strdup_printf("http://%s:%d", host, g_uri_get_port(uri))
		       : g_strdup_printf("http://%s", host);
	if (g_uri_get_port(uri) > 0 && g_uri_get_port(uri) != 443)
		return g_strdup_printf("https://%s:%d", host, g_uri_get_port(uri));
	return g_strdup_printf("https://%s", host);
}

/* ── widgets ─────────────────────────────────────────────────────────── */

static const gchar * const widget_keys[] = {
	"id", "name", "description", "icon", "contexts", "refresh", "size", "config", NULL
};

static const gchar * const widget_field_keys[] = {
	"key", "type", "label", "description", "placeholder", "default", "choices", "min", "max", NULL
};

/* every key of @map is one of @known, else an error naming @where */
static gboolean
known_keys(
	YamlMapping          *map,
	const gchar * const  *known,
	const gchar          *where,
	GError              **error
){
	guint k;

	for (k = 0; k < yaml_mapping_get_size(map); k++)
	{
		const gchar *key = yaml_mapping_get_key(map, k);

		if (key == NULL || !g_strv_contains(known, key))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: unknown key \"%s\"", where,
			            key != NULL ? key : "");
			return FALSE;
		}
	}
	return TRUE;
}

/* a whole number member in [@min, @max] (a missing one is @fallback) */
static gboolean
manifest_number(
	YamlMapping  *map,
	const gchar  *key,
	gint64        min,
	gint64        max,
	gint64        fallback,
	gint64       *out,
	const gchar  *where,
	GError      **error
){
	g_autofree gchar *text = NULL;
	g_autoptr(GError) local = NULL;

	if (!manifest_string(map, key, FALSE, 24, &text, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: %s", where, local->message);
		return FALSE;
	}
	if (text == NULL)
	{
		*out = fallback;
		return TRUE;
	}
	if (!g_ascii_string_to_signed(text, 10, min, max, out, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: %s: %s must be a whole number from %" G_GINT64_FORMAT " to %" G_GINT64_FORMAT, where,
		            key, min, max);
		return FALSE;
	}
	return TRUE;
}

/* one config: entry of a widget as a widget setting */
static LatticeWidgetField *
widget_field(
	YamlNode     *node,
	const gchar  *where,
	GError      **error
){
	g_autoptr(LatticeWidgetField) field = NULL;
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *key = NULL;
	g_autofree gchar *type = NULL;
	g_autofree gchar *label = NULL;
	g_autofree gchar *description = NULL;
	g_autofree gchar *placeholder = NULL;
	g_autofree gchar *def = NULL;
	g_autoptr(GError) local = NULL;
	LatticeWidgetFieldType kind;
	YamlMapping *map;
	gint64 min;
	gint64 max;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: a config entry must be a mapping",
		            where);
		return NULL;
	}
	map = yaml_node_get_mapping(node);
	if (!known_keys(map, widget_field_keys, where, error))
		return NULL;
	if (!manifest_string(map, "key", TRUE, 32, &key, &local) || !manifest_string(map, "type", TRUE, 16, &type, &local) ||
	    !manifest_string(map, "label", TRUE, 128, &label, &local) ||
	    !manifest_string(map, "description", FALSE, 512, &description, &local) ||
	    !manifest_string(map, "placeholder", FALSE, 256, &placeholder, &local) ||
	    !manifest_string(map, "default", FALSE, LATTICE_WIDGET_FIELD_VALUE_MAX, &def, &local) ||
	    !manifest_list(map, "choices", choices, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: %s", where, local->message);
		return NULL;
	}
	if (strcmp(type, "text") == 0)
		kind = LATTICE_WIDGET_FIELD_TEXT;
	else if (strcmp(type, "choice") == 0)
		kind = LATTICE_WIDGET_FIELD_CHOICE;
	else if (strcmp(type, "toggle") == 0)
		kind = LATTICE_WIDGET_FIELD_TOGGLE;
	else if (strcmp(type, "int") == 0)
		kind = LATTICE_WIDGET_FIELD_INT;
	else if (strcmp(type, "url") == 0)
		kind = LATTICE_WIDGET_FIELD_URL;
	else
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: %s: config type \"%s\" (text, choice, toggle, int or url)", where, type);
		return NULL;
	}
	field = lattice_widget_field_new(key, kind, label, &local);
	if (field == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: %s", where, local->message);
		return NULL;
	}
	if ((kind == LATTICE_WIDGET_FIELD_CHOICE) != (choices->len > 0) || (choices->len > 0 && choices->len < 2))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: %s: a choice needs 2 or more choices: (and only a choice has them)", where);
		return NULL;
	}
	if (kind == LATTICE_WIDGET_FIELD_INT)
	{
		if (!manifest_number(map, "min", G_MININT32, G_MAXINT32, 0, &min, where, error) ||
		    !manifest_number(map, "max", G_MININT32, G_MAXINT32, G_MAXINT32, &max, where, error))
			return NULL;
		if (min > max)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: min is above max", where);
			return NULL;
		}
		lattice_widget_field_set_range(field, min, max);
	}
	else if (yaml_mapping_get_member(map, "min") != NULL || yaml_mapping_get_member(map, "max") != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: only an int has min and max", where);
		return NULL;
	}
	if (choices->len > 0)
	{
		g_ptr_array_add(choices, NULL);
		lattice_widget_field_set_choices(field, (const gchar * const *)choices->pdata);
	}
	lattice_widget_field_set_description(field, description);
	lattice_widget_field_set_placeholder(field, placeholder);
	if (def != NULL && !lattice_widget_field_set_default(field, def, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: default: %s", where, local->message);
		return NULL;
	}
	return g_steal_pointer(&field);
}

/*
 * manifest_widgets:
 *
 * The manifest's widgets: list: at most LATTICE_PLUGIN_MAX_WIDGETS
 * mappings, each with a unique id ([a-z0-9_-], at most 32), a name, and
 * optionally a description, an icon (a symbolic icon name), contexts
 * (dashboard, room; default dashboard), refresh (seconds, at least
 * LATTICE_PLUGIN_WIDGET_MIN_REFRESH, 0 for by hand; default 300), size
 * ("WxH", default 2x2) and config (typed settings).  Each becomes a
 * widget type "plugin.<plugin id>.<widget id>".
 */
static gboolean
manifest_widgets(
	LatticePlugin  *self,
	YamlMapping    *map,
	GError        **error
){
	YamlNode *node;
	YamlSequence *seq;
	guint i;

	node = yaml_mapping_get_member(map, "widgets");
	if (node == NULL || yaml_node_get_node_type(node) == YAML_NODE_NULL)
		return TRUE;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: \"widgets\" must be a list");
		return FALSE;
	}
	seq = yaml_node_get_sequence(node);
	if (yaml_sequence_get_length(seq) > LATTICE_PLUGIN_MAX_WIDGETS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: at most %d widgets",
		            LATTICE_PLUGIN_MAX_WIDGETS);
		return FALSE;
	}
	for (i = 0; i < yaml_sequence_get_length(seq); i++)
	{
		YamlNode *item = yaml_sequence_get_element(seq, i);
		g_autoptr(LatticeWidgetType) type = NULL;
		g_autoptr(GPtrArray) contexts = g_ptr_array_new_with_free_func(g_free);
		g_autofree gchar *id = NULL;
		g_autofree gchar *name = NULL;
		g_autofree gchar *description = NULL;
		g_autofree gchar *icon = NULL;
		g_autofree gchar *size = NULL;
		g_autofree gchar *type_id = NULL;
		g_autofree gchar *where = g_strdup_printf("widgets: entry %u", i + 1);
		g_autoptr(GError) local = NULL;
		LatticeWidgetContext context = 0;
		YamlMapping *entry;
		YamlNode *config;
		gint64 refresh;
		guint width = 2;
		guint height = 2;
		guint k;
		const gchar *p;

		if (item == NULL || yaml_node_get_node_type(item) != YAML_NODE_MAPPING)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s is not a mapping", where);
			return FALSE;
		}
		entry = yaml_node_get_mapping(item);
		if (!known_keys(entry, widget_keys, where, error))
			return FALSE;
		if (!manifest_string(entry, "id", TRUE, 32, &id, &local) ||
		    !manifest_string(entry, "name", TRUE, 128, &name, &local) ||
		    !manifest_string(entry, "description", FALSE, 512, &description, &local) ||
		    !manifest_string(entry, "icon", FALSE, 64, &icon, &local) ||
		    !manifest_string(entry, "size", FALSE, 8, &size, &local) ||
		    !manifest_list(entry, "contexts", contexts, &local))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: %s", where, local->message);
			return FALSE;
		}
		for (p = id; *p != '\0'; p++)
		{
			if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_' && *p != '-')
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
				            "manifest: %s: id \"%s\" must be [a-z0-9_-]{1,32}", where, id);
				return FALSE;
			}
		}
		g_free(where);
		where = g_strdup_printf("widgets: %s", id);

		/* where it goes */
		for (k = 0; k < contexts->len; k++)
		{
			const gchar *c = g_ptr_array_index(contexts, k);

			if (strcmp(c, "dashboard") == 0)
				context |= LATTICE_WIDGET_CONTEXT_DASHBOARD;
			else if (strcmp(c, "room") == 0)
				context |= LATTICE_WIDGET_CONTEXT_ROOM;
			else
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
				            "manifest: %s: context \"%s\" (dashboard or room)", where, c);
				return FALSE;
			}
		}
		if (context == 0)
			context = LATTICE_WIDGET_CONTEXT_DASHBOARD;

		/* the type, unique in this plugin */
		type_id = g_strdup_printf("plugin.%s.%s", self->id, id);
		for (k = 0; k < self->widget_types->len; k++)
		{
			if (strcmp(lattice_widget_type_get_id(g_ptr_array_index(self->widget_types, k)), type_id) == 0)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s listed twice", where);
				return FALSE;
			}
		}
		type = lattice_widget_type_new(type_id, name, description, context, &local);
		if (type == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: %s", where, local->message);
			return FALSE;
		}
		lattice_widget_type_set_icon(type, icon != NULL ? icon : "application-x-addon-symbolic");
		lattice_widget_type_set_source(type, self->name != NULL ? self->name : self->id);

		/* how often, how big */
		if (!manifest_number(entry, "refresh", 0, LATTICE_WIDGET_MAX_REFRESH, 300, &refresh, where, error))
			return FALSE;
		if (refresh != 0 && refresh < LATTICE_PLUGIN_WIDGET_MIN_REFRESH)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: %s: refresh is 0 (by hand) or at least %d seconds", where,
			            LATTICE_PLUGIN_WIDGET_MIN_REFRESH);
			return FALSE;
		}
		lattice_widget_type_set_refresh(type, (guint)refresh, LATTICE_PLUGIN_WIDGET_MIN_REFRESH);
		if (size != NULL && (sscanf(size, "%ux%u", &width, &height) != 2 || width < 1 || height < 1 ||
		                     width > LATTICE_WIDGET_MAX_SPAN || height > LATTICE_WIDGET_MAX_SPAN))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: size is WxH, 1 to %d each", where,
			            LATTICE_WIDGET_MAX_SPAN);
			return FALSE;
		}
		lattice_widget_type_set_size(type, width, height);

		/* its settings */
		config = yaml_mapping_get_member(entry, "config");
		if (config != NULL && yaml_node_get_node_type(config) != YAML_NODE_NULL)
		{
			YamlSequence *fields;

			if (yaml_node_get_node_type(config) != YAML_NODE_SEQUENCE)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: config must be a list", where);
				return FALSE;
			}
			fields = yaml_node_get_sequence(config);
			if (yaml_sequence_get_length(fields) > LATTICE_WIDGET_TYPE_MAX_FIELDS)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: at most %d config entries", where,
				            LATTICE_WIDGET_TYPE_MAX_FIELDS);
				return FALSE;
			}
			for (k = 0; k < yaml_sequence_get_length(fields); k++)
			{
				g_autoptr(LatticeWidgetField) field = widget_field(yaml_sequence_get_element(fields, k), where, error);

				if (field == NULL)
					return FALSE;
				if (!lattice_widget_type_add_field(type, field))
				{
					g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: %s: config key \"%s\" listed twice",
					            where, lattice_widget_field_get_key(field));
					return FALSE;
				}
			}
		}
		g_ptr_array_add(self->widget_types, g_steal_pointer(&type));
	}
	return TRUE;
}

/*
 * settings_links_ok:
 *
 * What the settings say about each other and the suite: a shared setting
 * needs the plugin's suite:; a secret is `for` an origin setting of the
 * same plugin, shared exactly when that one is (so one token goes with
 * one site, for one plugin or for the whole suite).
 */
static gboolean
settings_links_ok(
	LatticePlugin  *self,
	GError        **error
){
	guint i;

	for (i = 0; i < self->settings->len; i++)
	{
		PluginSetting *s = g_ptr_array_index(self->settings, i);
		PluginSetting *site;

		if (s->shared && self->suite == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: shared needs the manifest's suite:", s->key);
			return FALSE;
		}
		if (s->type != LATTICE_PLUGIN_SETTING_SECRET)
			continue;
		site = find_setting(self, s->for_key);
		if (site == NULL || !site->origin || site->shared != s->shared)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: settings: %s: for: must name an origin setting, shared like it", s->key);
			return FALSE;
		}
	}
	return TRUE;
}

/*
 * lattice_plugin_host_is_loopback:
 *
 * Whether @host (lower case, as GUri gives it) is this computer: localhost
 * (or a name under .localhost), 127.0.0.0/8 or ::1.  Only these may be
 * reached over plain http.
 */
gboolean
lattice_plugin_host_is_loopback(
	const gchar *host
){
	g_autoptr(GInetAddress) address = NULL;

	if (host == NULL)
		return FALSE;
	if (strcmp(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost"))
		return TRUE;
	address = g_inet_address_new_from_string(host);
	return address != NULL && g_inet_address_get_is_loopback(address);
}

/*
 * manifest_modules:
 *
 * The manifest's modules: (Tallow only): at most 8 `.tlw` files a plugin
 * imports beside its entry, as `import NAME;` (the file's name without
 * `.tlw`: [a-z_][a-z0-9_]*, never `lattice`).  Each path is relative to
 * the folder the plugin's directory is in (where a suite keeps its shared
 * library: "venture-lib/venture.tlw"), must stay inside it (no `..`, no
 * absolute path, symlinks resolved) and exist.
 */
static gboolean
manifest_modules(
	LatticePlugin  *self,
	YamlMapping    *map,
	const gchar    *real_dir,
	GError        **error
){
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) resolved = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *parent = g_path_get_dirname(real_dir);
	guint i;

	if (!manifest_list(map, "modules", list, error))
		return FALSE;
	if (list->len > 0 && strcmp(self->runtime_name, "tallow") != 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: modules: are Tallow's");
		return FALSE;
	}
	if (list->len > 8)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: at most 8 modules");
		return FALSE;
	}
	for (i = 0; i < list->len; i++)
	{
		const gchar *path = g_ptr_array_index(list, i);
		g_autofree gchar *base = g_path_get_basename(path);
		g_autoptr(GError) local = NULL;
		gchar *full;
		const gchar *p;
		gboolean name_ok = g_str_has_suffix(base, ".tlw") && strlen(base) > 4 &&
		                   (g_ascii_islower(base[0]) || base[0] == '_');

		for (p = base; name_ok && p < base + strlen(base) - 4; p++)
			name_ok = g_ascii_islower(*p) || g_ascii_isdigit(*p) || *p == '_';
		if (!name_ok || strcmp(base, "lattice.tlw") == 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
			            "manifest: modules: \"%s\" must be NAME.tlw with NAME [a-z_][a-z0-9_]* (not lattice)", path);
			return FALSE;
		}
		full = lattice_path_resolve_inside(parent, path, &local);
		if (full == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: modules: %s", local->message);
			return FALSE;
		}
		g_ptr_array_add(resolved, full);
	}
	g_ptr_array_add(resolved, NULL);
	self->modules = (GStrv)g_ptr_array_free(g_steal_pointer(&resolved), FALSE);
	return TRUE;
}

/*
 * parse_manifest:
 *
 * Fills @self from the parsed manifest @map, refusing anything unknown or
 * malformed.  @real_dir is the resolved plugin directory.
 */
static gboolean
parse_manifest(
	LatticePlugin  *self,
	YamlMapping    *map,
	const gchar    *real_dir,
	GError        **error
){
	g_autofree gchar *entry = NULL;
	g_autoptr(GPtrArray) caps = NULL;
	g_autoptr(GPtrArray) hooks = NULL;
	guint i;

	/* every key must be known: a typo is an error, not a silent default */
	for (i = 0; i < yaml_mapping_get_size(map); i++)
	{
		const gchar *key = yaml_mapping_get_key(map, i);

		if (key == NULL || !g_strv_contains(manifest_keys, key))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: unknown key \"%s\"",
			            key != NULL ? key : "");
			return FALSE;
		}
	}

	if (!manifest_string(map, "id", TRUE, 64, &self->id, error) ||
	    !lattice_plugin_validate_id(self->id, error))
		return FALSE;
	if (!manifest_string(map, "name", FALSE, 128, &self->name, error) ||
	    !manifest_string(map, "version", FALSE, 64, &self->version, error) ||
	    !manifest_string(map, "description", FALSE, 1024, &self->description, error) ||
	    !manifest_string(map, "runtime", TRUE, 16, &self->runtime_name, error) ||
	    !manifest_string(map, "entry", TRUE, 255, &entry, error))
		return FALSE;
	/* a suite: plugins that share settings (one server, one token) */
	if (!manifest_string(map, "suite", FALSE, 32, &self->suite, error))
		return FALSE;
	if (self->suite != NULL && (!lattice_plugin_validate_id(self->suite, NULL) || strcmp(self->suite, self->id) == 0))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: suite \"%s\" must look like a plugin id and differ from this plugin's", self->suite);
		return FALSE;
	}
	if (self->name == NULL)
		self->name = g_strdup(self->id);
	if (self->version == NULL)
		self->version = g_strdup("0.0.0");
	if (self->description == NULL)
		self->description = g_strdup("");

	if (strcmp(self->runtime_name, "lua") != 0 && strcmp(self->runtime_name, "tallow") != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		            "manifest: unknown runtime \"%s\" (lua or tallow)", self->runtime_name);
		return FALSE;
	}

	/* the entry must stay inside the plugin directory, symlinks resolved */
	{
		g_autoptr(GError) local = NULL;

		self->entry_path = lattice_path_resolve_inside(real_dir, entry, &local);
		if (self->entry_path == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: entry: %s", local->message);
			return FALSE;
		}
	}
	if (!g_file_test(self->entry_path, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: entry \"%s\" is not a file", entry);
		return FALSE;
	}
	if (!manifest_modules(self, map, real_dir, error))
		return FALSE;

	/* requested capabilities: known names only, no duplicates */
	caps = g_ptr_array_new_with_free_func(g_free);
	if (!manifest_list(map, "capabilities", caps, error))
		return FALSE;
	for (i = 0; i < caps->len; i++)
	{
		const gchar *cap = g_ptr_array_index(caps, i);
		guint j;

		if (!lattice_plugin_capability_is_known(cap))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: unknown capability \"%s\"", cap);
			return FALSE;
		}
		for (j = 0; j < i; j++)
		{
			if (strcmp(cap, g_ptr_array_index(caps, j)) == 0)
			{
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
				            "manifest: capability \"%s\" listed twice", cap);
				return FALSE;
			}
		}
	}
	g_ptr_array_add(caps, NULL);
	self->requested = (GStrv)g_ptr_array_free(g_steal_pointer(&caps), FALSE);

	/* scoped capabilities: what they reach is declared, and declared
	 * only with the capability */
	if (!manifest_files(self, map, error) || !manifest_network(self, map, error) ||
	    !manifest_settings(self, map, error) || !settings_links_ok(self, error) ||
	    !manifest_widgets(self, map, error))
		return FALSE;
	if (g_strv_contains((const gchar * const *)self->requested, "widgets") != (self->widget_types->len > 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the widgets capability needs a widgets: list (and a widgets: list the "
		                    "capability)");
		return FALSE;
	}
	if (g_strv_contains((const gchar * const *)self->requested, "files") != (self->file_scopes->len > 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the files capability needs a files: list (and a files: list the capability)");
		return FALSE;
	}
	if (g_strv_contains((const gchar * const *)self->requested, "network") !=
	    (g_strv_length(self->network_origins) > 0 || has_origin_setting(self)))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the network capability needs a network: list of origins or an origin "
		                    "setting (and those need the capability)");
		return FALSE;
	}

	/* hooks: only the declared ones are ever called */
	hooks = g_ptr_array_new_with_free_func(g_free);
	if (!manifest_list(map, "hooks", hooks, error))
		return FALSE;
	for (i = 0; i < hooks->len; i++)
	{
		LatticePluginHook hook;

		if (!lattice_plugin_hook_from_string(g_ptr_array_index(hooks, i), &hook))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "manifest: unknown hook \"%s\"",
			            (const gchar *)g_ptr_array_index(hooks, i));
			return FALSE;
		}
		self->hooks |= 1u << hook;
	}
	/* media pickers show pictures from the network scope, opened by a command */
	if (g_strv_contains((const gchar * const *)self->requested, "media") &&
	    (!g_strv_contains((const gchar * const *)self->requested, "network") ||
	     !g_strv_contains((const gchar * const *)self->requested, "commands")))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the media capability needs network (where the pictures are) and commands "
		                    "(what opens a picker)");
		return FALSE;
	}
	/* cards are opened by a command too; what they ask for goes somewhere */
	if (g_strv_contains((const gchar * const *)self->requested, "choices") &&
	    !g_strv_contains((const gchar * const *)self->requested, "commands"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the choices capability needs commands (what opens a picker)");
		return FALSE;
	}
	if ((self->hooks & (1u << LATTICE_PLUGIN_HOOK_MEDIA_MORE)) != 0 &&
	    !g_strv_contains((const gchar * const *)self->requested, "media") &&
	    !g_strv_contains((const gchar * const *)self->requested, "choices"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the media_more hook needs the media or the choices capability");
		return FALSE;
	}
	if ((self->hooks & (1u << LATTICE_PLUGIN_HOOK_CHOICE)) != 0 &&
	    !g_strv_contains((const gchar * const *)self->requested, "choices"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the choice hook needs the choices capability");
		return FALSE;
	}
	if (self->widget_types->len > 0 && (self->hooks & (1u << LATTICE_PLUGIN_HOOK_WIDGET)) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: widgets need the widget hook (on_widget)");
		return FALSE;
	}
	if ((self->hooks & ((1u << LATTICE_PLUGIN_HOOK_WIDGET) | (1u << LATTICE_PLUGIN_HOOK_WIDGET_ACTION))) != 0 &&
	    self->widget_types->len == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN,
		                    "manifest: the widget hooks need a widgets: list");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_plugin_new_from_dir:
 * @dir: a plugin directory holding `plugin.yaml`
 * @error: return location for a #GError
 *
 * Reads and validates the manifest.  Refused with %LATTICE_ERROR_PLUGIN:
 * a missing, oversized (%LATTICE_PLUGIN_MANIFEST_MAX_BYTES) or malformed
 * manifest, an unknown key, runtime, capability or hook, an invalid id,
 * and an entry path that is absolute, contains `..`, or resolves (through
 * symlinks) outside @dir.  The plugin is not loaded.
 *
 * Returns: (transfer full) (nullable): the plugin, in state
 *   %LATTICE_PLUGIN_STATE_UNLOADED
 */
LatticePlugin *
lattice_plugin_new_from_dir(
	const gchar  *dir,
	GError      **error
){
	g_autoptr(LatticePlugin) self = NULL;
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *manifest = NULL;
	g_autofree gchar *text = NULL;
	gchar *real_dir;
	gsize len;
	YamlNode *root;

	g_return_val_if_fail(dir != NULL, NULL);

	real_dir = realpath(dir, NULL);
	if (real_dir == NULL || !g_file_test(real_dir, G_FILE_TEST_IS_DIR))
	{
		free(real_dir);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: not a directory", dir);
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_PLUGIN, NULL);
	self->dir = g_strdup(real_dir);
	free(real_dir);

	/* the manifest itself must also be a regular file inside the directory */
	manifest = lattice_path_resolve_inside(self->dir, LATTICE_PLUGIN_MANIFEST, &local);
	if (manifest == NULL || !g_file_test(manifest, G_FILE_TEST_IS_REGULAR))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: no usable %s%s%s", dir,
		            LATTICE_PLUGIN_MANIFEST, local != NULL ? ": " : "", local != NULL ? local->message : "");
		return NULL;
	}
	{
		GStatBuf st;

		if (g_stat(manifest, &st) != 0 || st.st_size > LATTICE_PLUGIN_MANIFEST_MAX_BYTES)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s is too large", dir,
			            LATTICE_PLUGIN_MANIFEST);
			return NULL;
		}
	}
	if (!g_file_get_contents(manifest, &text, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", dir, local->message);
		return NULL;
	}
	if (len > LATTICE_PLUGIN_MANIFEST_MAX_BYTES || memchr(text, '\0', len) != NULL ||
	    !g_utf8_validate(text, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s is not UTF-8 text", dir,
		            LATTICE_PLUGIN_MANIFEST);
		return NULL;
	}

	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s: %s", dir, LATTICE_PLUGIN_MANIFEST,
		            local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s must be a mapping", dir,
		            LATTICE_PLUGIN_MANIFEST);
		return NULL;
	}
	if (!parse_manifest(self, yaml_node_get_mapping(root), self->dir, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "%s: %s", dir, local->message);
		return NULL;
	}
	return g_steal_pointer(&self);
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * lattice_plugin_get_id:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the plugin's id
 */
const gchar *
lattice_plugin_get_id(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->id;
}

/**
 * lattice_plugin_get_name:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the human-readable name
 */
const gchar *
lattice_plugin_get_name(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->name;
}

/**
 * lattice_plugin_get_version:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the plugin's version string
 */
const gchar *
lattice_plugin_get_version(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->version;
}

/**
 * lattice_plugin_get_description:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the description (may be empty)
 */
const gchar *
lattice_plugin_get_description(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->description;
}

/**
 * lattice_plugin_get_runtime:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): `lua` or `tallow`
 */
const gchar *
lattice_plugin_get_runtime(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->runtime_name;
}

/**
 * lattice_plugin_get_dir:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the plugin's resolved directory
 */
const gchar *
lattice_plugin_get_dir(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->dir;
}

/**
 * lattice_plugin_get_entry_path:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none): the resolved entry script, inside the
 *   plugin's directory
 */
const gchar *
lattice_plugin_get_entry_path(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->entry_path;
}

/**
 * lattice_plugin_get_state:
 * @self: a #LatticePlugin
 *
 * Returns: the plugin's state
 */
LatticePluginState
lattice_plugin_get_state(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), LATTICE_PLUGIN_STATE_FAILED);
	return self->state;
}

/**
 * lattice_plugin_get_state_reason:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer none) (nullable): why the plugin is disabled or
 *   failed
 */
const gchar *
lattice_plugin_get_state_reason(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->reason;
}

/**
 * lattice_plugin_get_requested_capabilities:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer full) (array zero-terminated=1): the capabilities
 *   the manifest asks for (asking grants nothing)
 */
gchar **
lattice_plugin_get_requested_capabilities(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return g_strdupv(self->requested);
}

/**
 * lattice_plugin_get_granted_capabilities:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer full) (array zero-terminated=1): the capabilities
 *   `plugins.grants` gave the plugin, among those it requested
 */
gchar **
lattice_plugin_get_granted_capabilities(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return g_strdupv(self->granted);
}

/**
 * lattice_plugin_has_capability:
 * @self: a #LatticePlugin
 * @capability: a capability name
 *
 * Returns: %TRUE if @capability was granted (deny by default)
 */
gboolean
lattice_plugin_has_capability(
	LatticePlugin *self,
	const gchar   *capability
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	return capability != NULL && self->granted != NULL &&
	       g_strv_contains((const gchar * const *)self->granted, capability);
}

/* The scope lines of @capability; @display shortens paths under the home
 * directory to "~/..." (the fingerprint uses the absolute form). */
static gchar **
scope_lines(
	LatticePlugin *self,
	const gchar   *capability,
	gboolean       display
){
	const gchar *home = g_get_home_dir();
	GStrvBuilder *builder;
	gchar **out;
	guint i;

	if (g_strcmp0(capability, "network") == 0)
	{
		gchar **origins = effective_origins(self);
		guint k;

		/* an origin setting not filled in yet: said so, reaches nothing */
		for (k = 0; display && self->settings != NULL && k < self->settings->len; k++)
		{
			PluginSetting *s = g_ptr_array_index(self->settings, k);
			const gchar *value = s->origin ? lattice_plugin_get_setting(self, s->key) : "-";

			if (value == NULL || *value == '\0')
			{
				GStrvBuilder *more = g_strv_builder_new();

				g_strv_builder_addv(more, (const gchar **)origins);
				g_strv_builder_take(more, g_strdup_printf("(%s: not set yet; it reaches nothing until you set it)",
				                                          s->label));
				g_strfreev(origins);
				origins = g_strv_builder_end(more);
				g_strv_builder_unref(more);
			}
		}
		/*
		 * A suite's shared secret.  A suite is a name a manifest claims,
		 * nothing more: any plugin that writes `suite: "venture"` and
		 * repeats the suite's server and token settings is handed the
		 * saved server, and lattice adds the saved token to its requests
		 * there.  So that is part of what `network` reaches, in words
		 * the user reads before granting it and in the fingerprint the
		 * grant records: a plugin cannot gain a suite's credential by
		 * an update, or without the dialog having said so.  The line
		 * names the suite and the secret's key, which must be the real
		 * ones for the credential to be found, never the manifest's own
		 * label for it.
		 */
		for (k = 0; self->suite != NULL && self->settings != NULL && k < self->settings->len; k++)
		{
			PluginSetting *s = g_ptr_array_index(self->settings, k);
			GStrvBuilder *more;
			const gchar *site;

			if (s->type != LATTICE_PLUGIN_SETTING_SECRET || !s->shared)
				continue;
			site = lattice_plugin_get_setting(self, s->for_key);
			more = g_strv_builder_new();
			g_strv_builder_addv(more, (const gchar **)origins);
			if (!display)
				g_strv_builder_take(more, g_strdup_printf("suite %s secret %s for %s", self->suite, s->key,
				                                          s->for_key));
			else
				g_strv_builder_take(more, g_strdup_printf(
					"(its requests to %s carry the saved \"%s\" of the \"%s\" plugin suite, which it says it "
					"belongs to)", (site != NULL && *site != '\0') ? site : "that site", s->key, self->suite));
			g_strfreev(origins);
			origins = g_strv_builder_end(more);
			g_strv_builder_unref(more);
		}
		return origins;
	}
	if (g_strcmp0(capability, "files") != 0)
		return NULL;
	builder = g_strv_builder_new();
	for (i = 0; self->file_scopes != NULL && i < self->file_scopes->len; i++)
	{
		LatticePluginFileScope *scope = g_ptr_array_index(self->file_scopes, i);
		const gchar *path = scope->path;
		g_autofree gchar *shown = NULL;
		gsize home_len = home != NULL ? strlen(home) : 0;

		if (display && home_len > 1 && strncmp(path, home, home_len) == 0 &&
		    (path[home_len] == '/' || path[home_len] == '\0'))
			shown = g_strconcat("~", path + home_len, NULL);
		g_strv_builder_take(builder, g_strdup_printf("%s %s", scope->write ? "read and write" : "read",
		                                             shown != NULL ? shown : path));
	}
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_plugin_get_capability_scope:
 * @self: a #LatticePlugin
 * @capability: a capability name
 *
 * What a scoped capability reaches, as the manifest declares it, one
 * line each, for the consent dialog: for `files`, "read PATH" or "read
 * and write PATH" (paths under the home directory as "~/..."); for
 * `network`, the origins, and one line for every shared secret of the
 * suite the plugin says it belongs to (lattice adds that credential to
 * its requests).  %NULL for the other capabilities (they reach nothing
 * beyond their description).
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): the lines
 */
gchar **
lattice_plugin_get_capability_scope(
	LatticePlugin *self,
	const gchar   *capability
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return scope_lines(self, capability, TRUE);
}

/**
 * lattice_plugin_get_capability_digest:
 * @self: a #LatticePlugin
 * @capability: a capability name
 *
 * A short fingerprint (16 hex digits of a SHA-256) of what a scoped
 * capability reaches.  A grant of `files` or `network` records it
 * (`id:files@digest` in plugins.grants), so a plugin whose new version
 * reaches further than what the user approved loses the capability until
 * they approve again.  %NULL for unscoped capabilities.
 *
 * Returns: (transfer full) (nullable): the fingerprint
 */
gchar *
lattice_plugin_get_capability_digest(
	LatticePlugin *self,
	const gchar   *capability
){
	g_auto(GStrv) scope = NULL;
	g_autofree gchar *text = NULL;
	gchar *sum;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	/* absolute paths: the same "~/x" elsewhere is another folder */
	scope = scope_lines(self, capability, FALSE);
	if (scope == NULL)
		return NULL;
	text = g_strjoinv("\n", scope);
	sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
	sum[16] = '\0';
	return sum;
}

/**
 * lattice_plugin_get_setting_keys:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer full) (array zero-terminated=1): the keys of the
 *   manifest's settings, in its order
 */
gchar **
lattice_plugin_get_setting_keys(
	LatticePlugin *self
){
	GStrvBuilder *builder;
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; self->settings != NULL && i < self->settings->len; i++)
		g_strv_builder_add(builder, ((PluginSetting *)g_ptr_array_index(self->settings, i))->key);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_plugin_has_setting:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: whether the manifest declares @key
 */
gboolean
lattice_plugin_has_setting(
	LatticePlugin *self,
	const gchar   *key
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	return find_setting(self, key) != NULL;
}

/**
 * lattice_plugin_get_setting_type:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: what the setting holds (text for an unknown key)
 */
LatticePluginSettingType
lattice_plugin_get_setting_type(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), LATTICE_PLUGIN_SETTING_TEXT);
	s = find_setting(self, key);
	return s != NULL ? s->type : LATTICE_PLUGIN_SETTING_TEXT;
}

/**
 * lattice_plugin_get_setting_label:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): the label the manifest gives it
 */
const gchar *
lattice_plugin_get_setting_label(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	return s != NULL ? s->label : NULL;
}

/**
 * lattice_plugin_get_setting_description:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): what the setting is for
 */
const gchar *
lattice_plugin_get_setting_description(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	return s != NULL ? s->description : NULL;
}

/**
 * lattice_plugin_get_setting_placeholder:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): an example a text box shows while
 *   empty
 */
const gchar *
lattice_plugin_get_setting_placeholder(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	return s != NULL ? s->placeholder : NULL;
}

/**
 * lattice_plugin_get_setting_default:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): the value used until the user
 *   sets one (toggles default to "false", choices to their first choice)
 */
const gchar *
lattice_plugin_get_setting_default(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	return s != NULL ? s->def : NULL;
}

/**
 * lattice_plugin_get_setting_choices:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer full) (nullable) (array zero-terminated=1): a choice
 *   setting's values, in order
 */
gchar **
lattice_plugin_get_setting_choices(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	return s != NULL ? g_strdupv(s->choices) : NULL;
}

/**
 * lattice_plugin_get_setting_is_origin:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: whether the value is a site the network capability reaches
 *   (changing it changes what the user approves)
 */
gboolean
lattice_plugin_get_setting_is_origin(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	s = find_setting(self, key);
	return s != NULL && s->origin;
}

/**
 * lattice_plugin_get_suite:
 * @self: a #LatticePlugin
 *
 * The suite the manifest names: plugins that share their `shared`
 * settings (one server address, one token), stored once under the
 * suite's name in plugins.settings.
 *
 * Returns: (transfer none) (nullable): the suite, or %NULL
 */
const gchar *
lattice_plugin_get_suite(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return self->suite;
}

/**
 * lattice_plugin_get_setting_shared:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: whether @key is shared by the plugin's suite (set once for
 *   all of its plugins)
 */
gboolean
lattice_plugin_get_setting_shared(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	s = find_setting(self, key);
	return s != NULL && s->shared;
}

/*
 * lattice_plugin_get_secret_owner_internal:
 *
 * Where @key's secret is kept: "suite:<suite>" for a shared one, else
 * "plugin:<id>" (the secret store's name is that, ":" and the key).
 */
gchar *
lattice_plugin_get_secret_owner_internal(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s = find_setting(self, key);

	if (s == NULL || s->type != LATTICE_PLUGIN_SETTING_SECRET)
		return NULL;
	return s->shared ? g_strdup_printf("suite:%s", self->suite) : g_strdup_printf("plugin:%s", self->id);
}

/* the secret settings that are `for` the origin setting @origin_key */
gchar **
lattice_plugin_get_secrets_for_internal(
	LatticePlugin *self,
	const gchar   *origin_key
){
	GStrvBuilder *builder = g_strv_builder_new();
	gchar **out;
	guint i;

	for (i = 0; self->settings != NULL && i < self->settings->len; i++)
	{
		PluginSetting *s = g_ptr_array_index(self->settings, i);

		if (s->type == LATTICE_PLUGIN_SETTING_SECRET && g_strcmp0(s->for_key, origin_key) == 0)
			g_strv_builder_add(builder, s->key);
	}
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/* the modules: the Tallow runtime adds (resolved paths) */
const gchar * const *
lattice_plugin_get_modules_internal(
	LatticePlugin *self
){
	return (const gchar * const *)self->modules;
}

/*
 * lattice_plugin_secret_for_url_internal:
 *
 * The secret setting that goes with a request to @url: the first whose
 * `for` origin setting holds @url's origin now (and is saved).  @header
 * and @scheme get its header and scheme, @as where it goes ("header",
 * "query:NAME", "path").  NULL when none does: the request goes without.
 */
const gchar *
lattice_plugin_secret_for_url_internal(
	LatticePlugin  *self,
	const gchar    *url,
	const gchar   **header,
	const gchar   **scheme,
	const gchar   **as
){
	g_autofree gchar *origin = lattice_plugin_origin_from_url(url, FALSE);
	guint i;

	for (i = 0; origin != NULL && self->settings != NULL && i < self->settings->len; i++)
	{
		PluginSetting *s = g_ptr_array_index(self->settings, i);
		const gchar *site;

		if (s->type != LATTICE_PLUGIN_SETTING_SECRET ||
		    g_strcmp0(lattice_plugin_get_setting(self, s->key), LATTICE_PLUGIN_SECRET_SAVED) != 0)
			continue;
		site = lattice_plugin_get_setting(self, s->for_key);
		if (site == NULL || g_strcmp0(site, origin) != 0)
			continue;
		*header = s->header;
		*scheme = s->scheme;
		if (as != NULL)
			*as = s->as;
		return s->key;
	}
	return NULL;
}

/**
 * lattice_plugin_get_setting:
 * @self: a #LatticePlugin
 * @key: a setting key
 *
 * Returns: (transfer none) (nullable): the value the user set
 *   (`plugins.settings`), else the default; %NULL for neither or an
 *   unknown key
 */
const gchar *
lattice_plugin_get_setting(
	LatticePlugin *self,
	const gchar   *key
){
	PluginSetting *s;
	const gchar *value;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	s = find_setting(self, key);
	if (s == NULL)
		return NULL;
	value = self->setting_values != NULL ? g_hash_table_lookup(self->setting_values, key) : NULL;
	return value != NULL ? value : s->def;
}

/**
 * lattice_plugin_check_setting:
 * @self: a #LatticePlugin
 * @key: a setting key
 * @value: (nullable): a value for it (%NULL: the empty value)
 * @normalized: (out) (optional) (transfer full): the value to keep (an
 *   origin as "https://host[:port]")
 * @error: return location for a #GError
 *
 * Whether @value fits the setting: a toggle "true" or "false", a choice
 * one of its choices, text one line of UTF-8 of at most
 * %LATTICE_PLUGIN_SETTING_MAX_BYTES (an origin setting: an https site, or
 * empty).  %LATTICE_ERROR_NOT_FOUND for an unknown key,
 * %LATTICE_ERROR_INVALID otherwise.
 *
 * Returns: %TRUE when it fits
 */
gboolean
lattice_plugin_check_setting(
	LatticePlugin  *self,
	const gchar    *key,
	const gchar    *value,
	gchar         **normalized,
	GError        **error
){
	PluginSetting *s;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	if (normalized != NULL)
		*normalized = NULL;
	s = find_setting(self, key);
	if (s == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s has no setting \"%s\"", self->id,
		            key != NULL ? key : "");
		return FALSE;
	}
	return check_value(s, value, normalized, error);
}

/* The user's value of @key (checked by the caller); NULL forgets it. */
void
lattice_plugin_set_setting_internal(
	LatticePlugin *self,
	const gchar   *key,
	const gchar   *value
){
	if (self->setting_values == NULL || find_setting(self, key) == NULL)
		return;
	if (value == NULL)
		g_hash_table_remove(self->setting_values, key);
	else
		g_hash_table_replace(self->setting_values, g_strdup(key), g_strdup(value));
}

/* Forgets every value the user set (they come again from plugins.settings). */
void
lattice_plugin_clear_settings_internal(
	LatticePlugin *self
){
	if (self->setting_values != NULL)
		g_hash_table_remove_all(self->setting_values);
}

/* The files: scopes (LatticePluginFileScope*), for the host functions. */
GPtrArray *
lattice_plugin_get_file_scopes_internal(
	LatticePlugin *self
){
	return self->file_scopes;
}

/* Whether the manifest's network: list holds @url's origin. */
gboolean
lattice_plugin_network_allows_internal(
	LatticePlugin *self,
	const gchar   *url
){
	g_autofree gchar *origin = lattice_plugin_origin_from_url(url, FALSE);
	g_auto(GStrv) origins = NULL;

	if (origin == NULL)
		return FALSE;
	/* the manifest's sites and those its origin settings hold now */
	origins = effective_origins(self);
	return g_strv_contains((const gchar * const *)origins, origin);
}

/**
 * lattice_plugin_has_hook:
 * @self: a #LatticePlugin
 * @hook: a #LatticePluginHook
 *
 * Returns: %TRUE if the manifest declares @hook
 */
gboolean
lattice_plugin_has_hook(
	LatticePlugin     *self,
	LatticePluginHook  hook
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), FALSE);
	return (guint)hook < 32 && (self->hooks & (1u << hook)) != 0;
}

/**
 * lattice_plugin_get_commands:
 * @self: a #LatticePlugin
 *
 * Returns: (transfer full) (array zero-terminated=1): the `/commands`
 *   the plugin registered while loading
 */
gchar **
lattice_plugin_get_commands(
	LatticePlugin *self
){
	GStrvBuilder *builder;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; i < self->commands->len; i++)
		g_strv_builder_add(builder, g_ptr_array_index(self->commands, i));
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

/* ── internals ───────────────────────────────────────────────────────── */

void
lattice_plugin_set_state(
	LatticePlugin      *self,
	LatticePluginState  state,
	const gchar        *reason
){
	g_free(self->reason);
	self->reason = g_strdup(reason);
	self->state = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE_REASON]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

void
lattice_plugin_set_granted(
	LatticePlugin       *self,
	const gchar * const *granted
){
	g_strfreev(self->granted);
	self->granted = granted != NULL ? g_strdupv((gchar **)granted) : g_new0(gchar *, 1);
}

void
lattice_plugin_set_manager(
	LatticePlugin        *self,
	LatticePluginManager *manager
){
	if (self->manager != NULL)
		g_object_remove_weak_pointer(G_OBJECT(self->manager), (gpointer *)&self->manager);
	self->manager = manager;
	if (manager != NULL)
		g_object_add_weak_pointer(G_OBJECT(manager), (gpointer *)&self->manager);
}

LatticePluginManager *
lattice_plugin_get_manager(
	LatticePlugin *self
){
	return self->manager;
}

/*
 * lattice_plugin_set_storage_internal:
 *
 * Hands the plugin the store its `storage` capability reads and writes:
 * @store (a reference is taken) or, when it could not be read, @error (a
 * copy is kept).  Both NULL forgets it.  Main thread.
 */
void
lattice_plugin_set_storage_internal(
	LatticePlugin *self,
	JsonObject    *store,
	const GError  *error
){
	g_clear_pointer(&self->storage, json_object_unref);
	g_clear_error(&self->storage_error);
	if (store != NULL)
		self->storage = json_object_ref(store);
	else if (error != NULL)
		self->storage_error = g_error_copy(error);
}

/*
 * lattice_plugin_get_storage_internal:
 *
 * The store handed over by lattice_plugin_set_storage_internal(), never
 * read from disk here.  A store that could not be read is that error; a
 * plugin whose store was never read (not loaded through its manager) is
 * LATTICE_ERROR_FAILED.
 *
 * Returns: (transfer none) (nullable): the store
 */
JsonObject *
lattice_plugin_get_storage_internal(
	LatticePlugin  *self,
	GError        **error
){
	if (self->storage != NULL)
		return self->storage;
	if (self->storage_error != NULL)
		g_propagate_error(error, g_error_copy(self->storage_error));
	else
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "plugin storage for %s is not loaded",
		            self->id);
	return NULL;
}

void
lattice_plugin_set_runtime_object(
	LatticePlugin        *self,
	LatticePluginRuntime *runtime
){
	if (self->runtime != NULL && self->runtime != runtime)
		lattice_plugin_runtime_unload(self->runtime);
	g_set_object(&self->runtime, runtime);
}

LatticePluginRuntime *
lattice_plugin_get_runtime_object(
	LatticePlugin *self
){
	return self->runtime;
}

void
lattice_plugin_add_command(
	LatticePlugin *self,
	const gchar   *name
){
	g_ptr_array_add(self->commands, g_strdup(name));
}

guint
lattice_plugin_get_n_commands(
	LatticePlugin *self
){
	return self->commands->len;
}

void
lattice_plugin_clear_commands(
	LatticePlugin *self
){
	g_ptr_array_set_size(self->commands, 0);
}

void
lattice_plugin_begin_call(
	LatticePlugin *self,
	gint           hook,
	gboolean       registering
){
	self->call_hook = hook;
	self->registering = registering;
	self->sends = 0;
	self->effects = 0;
	self->effect_bytes = 0;
	self->vetoed = FALSE;
	g_clear_pointer(&self->veto_reason, g_free);
}

void
lattice_plugin_end_call(
	LatticePlugin *self
){
	self->call_hook = -1;
	self->registering = FALSE;
	g_clear_pointer(&self->call_room, g_free);
}

/* the room of the /command about to run (set by the manager, cleared at the end of the call) */
void
lattice_plugin_set_call_room_internal(
	LatticePlugin *self,
	const gchar   *room_id
){
	g_free(self->call_room);
	self->call_room = g_strdup(room_id);
}

/* (nullable) the room of the /command running now */
const gchar *
lattice_plugin_get_call_room_internal(
	LatticePlugin *self
){
	return self->call_room;
}

gboolean
lattice_plugin_take_veto(
	LatticePlugin  *self,
	gchar         **reason
){
	gboolean vetoed;

	vetoed = self->vetoed;
	if (reason != NULL)
		*reason = g_steal_pointer(&self->veto_reason);
	else
		g_clear_pointer(&self->veto_reason, g_free);
	self->vetoed = FALSE;
	return vetoed;
}

gboolean
lattice_plugin_is_registering(
	LatticePlugin *self
){
	return self->registering;
}

gint
lattice_plugin_get_call_hook(
	LatticePlugin *self
){
	return self->call_hook;
}

gboolean
lattice_plugin_count_send(
	LatticePlugin *self
){
	if (self->sends >= LATTICE_PLUGIN_MAX_SENDS_PER_CALL)
		return FALSE;
	self->sends++;
	return TRUE;
}

/* one more effect of @bytes waiting for the end of the call; FALSE past the caps */
gboolean
lattice_plugin_count_effect(
	LatticePlugin *self,
	gsize          bytes
){
	if (self->effects >= LATTICE_PLUGIN_MAX_EFFECTS_PER_CALL ||
	    bytes > LATTICE_PLUGIN_MAX_EFFECT_BYTES_PER_CALL - self->effect_bytes)
		return FALSE;
	self->effects++;
	self->effect_bytes += bytes;
	return TRUE;
}

void
lattice_plugin_set_veto(
	LatticePlugin *self,
	const gchar   *reason
){
	self->vetoed = TRUE;
	g_free(self->veto_reason);
	self->veto_reason = g_strdup(reason);
}

/**
 * lattice_plugin_get_widget_types:
 * @self: a #LatticePlugin
 *
 * The widget types the manifest declares (`widgets:`), as
 * "plugin.<plugin id>.<widget id>".  They are offered for placing only
 * while the plugin is loaded and granted `widgets`.
 *
 * Returns: (transfer container) (element-type LatticeWidgetType): the
 *   types
 */
GPtrArray *
lattice_plugin_get_widget_types(
	LatticePlugin *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	return g_ptr_array_ref(self->widget_types);
}

/**
 * lattice_plugin_widget_type_to_widget_id:
 * @self: a #LatticePlugin
 * @type_id: a widget type id
 *
 * Returns: (nullable): the manifest's widget id of @type_id ("assigned"
 *   of "plugin.gh-issue.assigned"), or %NULL when it is not this plugin's
 */
const gchar *
lattice_plugin_widget_type_to_widget_id(
	LatticePlugin *self,
	const gchar   *type_id
){
	gsize prefix;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	if (type_id == NULL || !g_str_has_prefix(type_id, "plugin.") ||
	    strncmp(type_id + 7, self->id, strlen(self->id)) != 0)
		return NULL;
	prefix = 7 + strlen(self->id);
	if (type_id[prefix] != '.' || type_id[prefix + 1] == '\0')
		return NULL;
	return type_id + prefix + 1;
}
