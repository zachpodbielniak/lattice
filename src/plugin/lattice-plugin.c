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

static const GEnumValue hook_values[] = {
	{ LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED, "LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED", "message-received" },
	{ LATTICE_PLUGIN_HOOK_BEFORE_SEND, "LATTICE_PLUGIN_HOOK_BEFORE_SEND", "before-send" },
	{ LATTICE_PLUGIN_HOOK_COMMAND, "LATTICE_PLUGIN_HOOK_COMMAND", "command" },
	{ LATTICE_PLUGIN_HOOK_ROOM_OPENED, "LATTICE_PLUGIN_HOOK_ROOM_OPENED", "room-opened" },
	{ LATTICE_PLUGIN_HOOK_TIMER, "LATTICE_PLUGIN_HOOK_TIMER", "timer" },
	{ LATTICE_PLUGIN_HOOK_HTTP_RESPONSE, "LATTICE_PLUGIN_HOOK_HTTP_RESPONSE", "http-response" },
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
	"read_messages", "send_messages", "notify", "storage", "network", "commands", NULL
};

/**
 * lattice_plugin_capability_is_known:
 * @capability: a capability name
 *
 * The capabilities are `read_messages`, `send_messages`, `notify`,
 * `storage`, `network` and `commands`.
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
	gchar                *dir;        /* resolved (realpath) */
	gchar                *entry_path; /* resolved, inside dir */
	GStrv                 requested;
	GStrv                 granted;
	guint                 hooks;      /* bit per LatticePluginHook */

	LatticePluginState    state;
	gchar                *reason;

	LatticePluginRuntime *runtime;
	LatticePluginManager *manager;    /* weak */
	GPtrArray            *commands;

	/* per-call context (lattice_plugin_begin_call) */
	gint                  call_hook;
	gboolean              registering;
	guint                 sends;
	gboolean              vetoed;
	gchar                *veto_reason;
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
	g_free(self->dir);
	g_free(self->entry_path);
	g_strfreev(self->requested);
	g_strfreev(self->granted);
	g_free(self->reason);
	g_free(self->veto_reason);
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
	"id", "name", "version", "description", "runtime", "entry", "capabilities", "hooks", NULL
};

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
	self->vetoed = FALSE;
	g_clear_pointer(&self->veto_reason, g_free);
}

void
lattice_plugin_end_call(
	LatticePlugin *self
){
	self->call_hook = -1;
	self->registering = FALSE;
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

void
lattice_plugin_set_veto(
	LatticePlugin *self,
	const gchar   *reason
){
	self->vetoed = TRUE;
	g_free(self->veto_reason);
	self->veto_reason = g_strdup(reason);
}
