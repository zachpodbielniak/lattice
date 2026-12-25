/* lattice-config.c - loaded, validated, comment-preserving configuration
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The configuration is kept as the parsed YAML tree itself (yaml-glib with
 * comment capture), not copied into a struct: that is what lets a setting
 * changed in the UI be written back with every comment, blank line and
 * unknown key the user had still in place.
 *
 * Reads never fail.  A missing or invalid value yields the schema default
 * and an entry in lattice_config_get_warnings(), so a typo in one option
 * cannot stop the client from starting.  Writes are validated against the
 * schema and refused with LATTICE_ERROR_CONFIG.
 */

#include "lattice.h"
#include "config/lattice-config-private.h"

#include <string.h>
#include <glib/gstdio.h>
#include <yaml-glib.h>

#include "lattice-default-config.h"

/**
 * LatticeConfig:
 *
 * The client configuration.  Create with lattice_config_load() (search the
 * standard paths) or lattice_config_new() (built-in defaults).
 */
struct _LatticeConfig
{
	GObject     parent_instance;

	YamlNode   *root;        /* the document; always a mapping */
	gchar      *path;        /* file it was read from, NULL for built-in */
	gchar      *save_path;   /* where lattice_config_save() writes */
	gchar      *loaded_hash; /* SHA-256 of the file as read (or last queued for saving), for conflict detection */
	GPtrArray  *warnings;    /* (element-type utf8) */
	guint       save_seq;    /* saves queued: a failed save resets the hash only if it was the last */
};

G_DEFINE_FINAL_TYPE(LatticeConfig, lattice_config, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PATH,
	PROP_SAVE_PATH,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── tree helpers ────────────────────────────────────────────────────── */

/*
 * lookup_node:
 *
 * Walks a dotted key through nested mappings.  Returns (transfer none) the
 * value node, or NULL if any component is missing or not a mapping.
 */
static YamlNode *
lookup_node(
	YamlNode    *root,
	const gchar *key
){
	g_auto(GStrv) parts = NULL;
	YamlNode *node;
	guint i;

	if (root == NULL)
		return NULL;
	parts = g_strsplit(key, ".", -1);
	node = root;
	for (i = 0; parts[i] != NULL; i++)
	{
		if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
			return NULL;
		node = yaml_mapping_get_member(yaml_node_get_mapping(node), parts[i]);
		if (node == NULL)
			return NULL;
	}
	return node;
}

/*
 * scalar_text:
 *
 * The raw text of a scalar node, or NULL for anything else.
 */
static const gchar *
scalar_text(
	YamlNode *node
){
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

static void
add_warning(
	LatticeConfig *self,
	const gchar   *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
add_warning(
	LatticeConfig *self,
	const gchar   *format,
	...
){
	va_list args;
	gchar *msg;

	va_start(args, format);
	msg = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(self->warnings, msg);
}

/*
 * validate_tree:
 *
 * Records a warning for every unknown key (walking every mapping) and for
 * every present option whose value fails the schema.  Unknown keys are kept
 * in the tree and written back untouched: they may belong to a newer
 * lattice, and silently deleting a user's settings is never acceptable.
 */
static void
validate_mapping(
	LatticeConfig *self,
	YamlMapping   *mapping,
	const gchar   *prefix
){
	guint i;
	guint n;

	n = yaml_mapping_get_size(mapping);
	for (i = 0; i < n; i++)
	{
		const gchar *name;
		g_autofree gchar *key = NULL;
		const LatticeConfigOption *opt;
		YamlNode *value;

		name = yaml_mapping_get_key(mapping, i);
		value = yaml_mapping_get_value(mapping, i);
		key = (prefix != NULL) ? g_strdup_printf("%s.%s", prefix, name) : g_strdup(name);
		opt = lattice_config_schema_lookup(key);
		if (opt == NULL)
		{
			add_warning(self, "unknown option \"%s\" (kept, ignored)", key);
			continue;
		}
		if (opt->type == LATTICE_CONFIG_TYPE_SECTION)
		{
			if (yaml_node_get_node_type(value) == YAML_NODE_MAPPING)
				validate_mapping(self, yaml_node_get_mapping(value), key);
			else if (yaml_node_get_node_type(value) != YAML_NODE_NULL)
				add_warning(self, "\"%s\" must be a section (mapping); its options use defaults", key);
			continue;
		}
		if (opt->type == LATTICE_CONFIG_TYPE_STRING_LIST)
		{
			if (yaml_node_get_node_type(value) != YAML_NODE_SEQUENCE &&
			    yaml_node_get_node_type(value) != YAML_NODE_NULL)
				add_warning(self, "\"%s\" must be a list; using the default", key);
			continue;
		}
		{
			g_autoptr(GError) err = NULL;
			const gchar *text = scalar_text(value);

			if (text == NULL)
			{
				add_warning(self, "\"%s\" must be a single value; using the default", key);
				continue;
			}
			if (!lattice_config_option_validate(opt, text, &err))
				add_warning(self, "%s; using the default \"%s\"", err->message, opt->default_value);
		}
	}
}

/*
 * parse_into:
 *
 * Parses @text (from @origin, for messages) with comment capture and makes
 * it this config's tree.  An empty document is treated as an empty
 * mapping: an empty config file means "all defaults", not an error.
 */
static gboolean
parse_into(
	LatticeConfig  *self,
	const gchar    *text,
	const gchar    *origin,
	GError        **error
){
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	YamlNode *root;

	parser = yaml_parser_new();
	yaml_parser_set_capture_comments(parser, TRUE);
	if (!yaml_parser_load_from_data(parser, text, -1, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "%s: %s", origin, local->message);
		return FALSE;
	}
	root = yaml_parser_steal_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) == YAML_NODE_NULL)
	{
		g_autoptr(YamlMapping) empty = yaml_mapping_new();

		if (root != NULL)
			yaml_node_unref(root);
		root = yaml_node_new_mapping(empty);
	}
	if (yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		yaml_node_unref(root);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		            "%s: the top level must be a mapping of sections", origin);
		return FALSE;
	}
	g_clear_pointer(&self->root, yaml_node_unref);
	self->root = root;
	g_ptr_array_set_size(self->warnings, 0);
	validate_mapping(self, yaml_node_get_mapping(root), NULL);
	return TRUE;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_config_finalize(
	GObject *object
){
	LatticeConfig *self;

	self = LATTICE_CONFIG(object);
	g_clear_pointer(&self->root, yaml_node_unref);
	g_clear_pointer(&self->path, g_free);
	g_clear_pointer(&self->save_path, g_free);
	g_clear_pointer(&self->loaded_hash, g_free);
	g_clear_pointer(&self->warnings, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_config_parent_class)->finalize(object);
}

static void
lattice_config_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeConfig *self;

	self = LATTICE_CONFIG(object);
	switch (prop_id)
	{
	case PROP_PATH:
		g_value_set_string(value, self->path);
		break;
	case PROP_SAVE_PATH:
		g_value_set_string(value, self->save_path);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_config_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	switch (prop_id)
	{
	case PROP_SAVE_PATH:
		lattice_config_set_save_path(LATTICE_CONFIG(object), g_value_get_string(value));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_config_class_init(
	LatticeConfigClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_config_finalize;
	object_class->get_property = lattice_config_get_property;
	object_class->set_property = lattice_config_set_property;

	/**
	 * LatticeConfig:path:
	 *
	 * The file the configuration was read from, or %NULL for the built-in
	 * defaults.
	 */
	props[PROP_PATH] = g_param_spec_string("path", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * LatticeConfig:save-path:
	 *
	 * Where lattice_config_save() writes: the loaded file, or the user
	 * config path when running on built-in defaults.
	 */
	props[PROP_SAVE_PATH] = g_param_spec_string("save-path", NULL, NULL, NULL,
	                                            G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY |
	                                            G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);

	/**
	 * LatticeConfig::changed:
	 * @self: the config
	 * @key: the dotted option key that changed
	 *
	 * Emitted after a setter changes a value (not on load).  Detailed by
	 * the key, so `changed::ui.theme` observes one option.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
	                                       G_SIGNAL_RUN_LAST | G_SIGNAL_DETAILED,
	                                       0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_config_init(
	LatticeConfig *self
){
	self->warnings = g_ptr_array_new_with_free_func(g_free);
}

/* ── construction and search ─────────────────────────────────────────── */

/**
 * lattice_config_get_default_yaml:
 *
 * Returns the built-in default configuration: the text of
 * data/default-config.yaml compiled into the library.
 *
 * Returns: (transfer none): the YAML text
 */
const gchar *
lattice_config_get_default_yaml(void)
{
	return lattice_default_config_yaml;
}

/**
 * lattice_config_get_user_path:
 *
 * Returns: (transfer full): `$XDG_CONFIG_HOME/lattice/config.yaml`
 *   (normally `~/.config/lattice/config.yaml`)
 */
gchar *
lattice_config_get_user_path(void)
{
	return g_build_filename(g_get_user_config_dir(), "lattice", "config.yaml", NULL);
}

/**
 * lattice_config_new:
 *
 * Creates a configuration holding the built-in defaults.  Its save path is
 * the user config path, so settings changed in the UI create
 * `~/.config/lattice/config.yaml` with the full commented template.
 *
 * Returns: (transfer full): a new #LatticeConfig
 */
LatticeConfig *
lattice_config_new(void)
{
	LatticeConfig *self;
	g_autoptr(GError) error = NULL;

	self = g_object_new(LATTICE_TYPE_CONFIG, NULL);
	if (!parse_into(self, lattice_default_config_yaml, "built-in defaults", &error))
		g_error("built-in default config does not parse: %s", error->message);
	self->save_path = lattice_config_get_user_path();
	return self;
}

/**
 * lattice_config_new_from_file:
 * @path: a YAML file
 * @error: return location for a #GError
 *
 * Reads one file.  Syntax errors and a non-mapping top level fail; bad
 * values do not (see lattice_config_get_warnings()).
 *
 * Returns: (transfer full) (nullable): the config, or %NULL on error
 */
LatticeConfig *
lattice_config_new_from_file(
	const gchar  *path,
	GError      **error
){
	g_autoptr(LatticeConfig) self = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) local = NULL;
	gsize len;

	g_return_val_if_fail(path != NULL, NULL);
	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	if (!g_file_get_contents(path, &text, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s", local->message);
		return NULL;
	}
	if (memchr(text, '\0', len) != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "%s: contains NUL bytes", path);
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_CONFIG, NULL);
	if (!parse_into(self, text, path, error))
		return NULL;
	self->path = g_strdup(path);
	self->save_path = g_strdup(path);
	self->loaded_hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, (const guchar *)text, len);
	return g_steal_pointer(&self);
}

/**
 * lattice_config_find_path:
 *
 * Searches, in order: `$LATTICE_CONFIG`, `$XDG_CONFIG_HOME/lattice/config.yaml`,
 * each `$XDG_CONFIG_DIRS` entry's `lattice/config.yaml`, then
 * `$(SYSCONFDIR)/lattice/config.yaml`.
 *
 * Returns: (transfer full) (nullable): the first existing file, or %NULL
 */
gchar *
lattice_config_find_path(void)
{
	const gchar *env;
	const gchar * const *dirs;
	g_autofree gchar *user = NULL;
	g_autofree gchar *sys = NULL;
	guint i;

	env = g_getenv("LATTICE_CONFIG");
	if (env != NULL && *env != '\0')
		return g_strdup(env);

	user = lattice_config_get_user_path();
	if (g_file_test(user, G_FILE_TEST_IS_REGULAR))
		return g_steal_pointer(&user);

	dirs = g_get_system_config_dirs();
	for (i = 0; dirs != NULL && dirs[i] != NULL; i++)
	{
		g_autofree gchar *p = g_build_filename(dirs[i], "lattice", "config.yaml", NULL);

		if (g_file_test(p, G_FILE_TEST_IS_REGULAR))
			return g_steal_pointer(&p);
	}

	sys = g_build_filename(LATTICE_SYSCONFDIR, "lattice", "config.yaml", NULL);
	if (g_file_test(sys, G_FILE_TEST_IS_REGULAR))
		return g_steal_pointer(&sys);
	return NULL;
}

/**
 * lattice_config_load:
 * @explicit_path: (nullable): a path from `--config`, or %NULL to search
 * @error: return location for a #GError
 *
 * Loads @explicit_path (which must exist), else the first file found by
 * lattice_config_find_path() (`$LATTICE_CONFIG` must exist too when set),
 * else the built-in defaults.  A config found in a system directory is
 * read but saved to the user path, never written back to /etc.
 *
 * Returns: (transfer full) (nullable): the config, or %NULL on error
 */
LatticeConfig *
lattice_config_load(
	const gchar  *explicit_path,
	GError      **error
){
	g_autofree gchar *found = NULL;
	g_autofree gchar *user = NULL;
	LatticeConfig *self;

	g_return_val_if_fail(error == NULL || *error == NULL, NULL);

	if (explicit_path != NULL)
		return lattice_config_new_from_file(explicit_path, error);

	found = lattice_config_find_path();
	if (found == NULL)
		return lattice_config_new();

	self = lattice_config_new_from_file(found, error);
	if (self == NULL)
		return NULL;

	user = lattice_config_get_user_path();
	if (g_getenv("LATTICE_CONFIG") == NULL && g_strcmp0(found, user) != 0)
	{
		g_free(self->save_path);
		self->save_path = g_steal_pointer(&user);
	}
	return self;
}

/* ── accessors ───────────────────────────────────────────────────────── */

/**
 * lattice_config_get_path:
 * @self: a #LatticeConfig
 *
 * Returns: (transfer none) (nullable): the file read, or %NULL for defaults
 */
const gchar *
lattice_config_get_path(
	LatticeConfig *self
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);
	return self->path;
}

/**
 * lattice_config_get_save_path:
 * @self: a #LatticeConfig
 *
 * Returns: (transfer none): where lattice_config_save() writes
 */
const gchar *
lattice_config_get_save_path(
	LatticeConfig *self
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);
	return self->save_path;
}

/**
 * lattice_config_set_save_path:
 * @self: a #LatticeConfig
 * @path: the new save destination
 *
 * Redirects saving (e.g. for tests or `--config` export).
 */
void
lattice_config_set_save_path(
	LatticeConfig *self,
	const gchar   *path
){
	g_return_if_fail(LATTICE_IS_CONFIG(self));
	g_return_if_fail(path != NULL);

	if (g_strcmp0(self->save_path, path) == 0)
		return;
	g_free(self->save_path);
	self->save_path = g_strdup(path);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SAVE_PATH]);
}

/**
 * lattice_config_get_warnings:
 * @self: a #LatticeConfig
 *
 * Problems found while loading: unknown keys and invalid values (which
 * fall back to defaults).  Frontends show these once at start-up.
 *
 * Returns: (transfer none) (element-type utf8): the warning messages
 */
GPtrArray *
lattice_config_get_warnings(
	LatticeConfig *self
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);
	return self->warnings;
}

/**
 * lattice_config_is_set:
 * @self: a #LatticeConfig
 * @key: a dotted option key
 *
 * Returns: %TRUE if the file sets @key explicitly (valid or not)
 */
gboolean
lattice_config_is_set(
	LatticeConfig *self,
	const gchar   *key
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);
	return lookup_node(self->root, key) != NULL;
}

/*
 * valid_text:
 *
 * The validated scalar text for @key, or the schema default.  Unknown
 * keys are a programming error and return NULL with a critical.
 */
static const gchar *
valid_text(
	LatticeConfig              *self,
	const gchar                *key,
	LatticeConfigType           want,
	const LatticeConfigOption **out_option
){
	const LatticeConfigOption *opt;
	const gchar *text;

	opt = lattice_config_schema_lookup(key);
	if (opt == NULL)
	{
		g_critical("lattice_config: unknown option \"%s\"", key);
		return NULL;
	}
	if (opt->type != want && !(want == LATTICE_CONFIG_TYPE_STRING && opt->type == LATTICE_CONFIG_TYPE_ENUM))
	{
		g_critical("lattice_config: option \"%s\" read with the wrong type", key);
		return NULL;
	}
	if (out_option != NULL)
		*out_option = opt;
	text = scalar_text(lookup_node(self->root, key));
	if (text != NULL && lattice_config_option_validate(opt, text, NULL))
		return text;
	return opt->default_value;
}

/**
 * lattice_config_get_string:
 * @self: a #LatticeConfig
 * @key: a string or enum option key
 *
 * Returns: (transfer full) (nullable): the value or its default
 */
gchar *
lattice_config_get_string(
	LatticeConfig *self,
	const gchar   *key
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);
	g_return_val_if_fail(key != NULL, NULL);
	return g_strdup(valid_text(self, key, LATTICE_CONFIG_TYPE_STRING, NULL));
}

/**
 * lattice_config_get_int:
 * @self: a #LatticeConfig
 * @key: an integer option key
 *
 * Returns: the value or its default
 */
gint64
lattice_config_get_int(
	LatticeConfig *self,
	const gchar   *key
){
	const gchar *text;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), 0);
	g_return_val_if_fail(key != NULL, 0);
	text = valid_text(self, key, LATTICE_CONFIG_TYPE_INT, NULL);
	return text != NULL ? g_ascii_strtoll(text, NULL, 10) : 0;
}

/**
 * lattice_config_get_boolean:
 * @self: a #LatticeConfig
 * @key: a boolean option key
 *
 * Returns: the value or its default
 */
gboolean
lattice_config_get_boolean(
	LatticeConfig *self,
	const gchar   *key
){
	const gchar *text;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);
	text = valid_text(self, key, LATTICE_CONFIG_TYPE_BOOLEAN, NULL);
	return text != NULL && g_ascii_strcasecmp(text, "true") == 0;
}

/**
 * lattice_config_get_string_list:
 * @self: a #LatticeConfig
 * @key: a string-list option key
 *
 * Non-scalar elements are skipped.
 *
 * Returns: (transfer full) (array zero-terminated=1): the list (possibly
 *   empty), or the default
 */
gchar **
lattice_config_get_string_list(
	LatticeConfig *self,
	const gchar   *key
){
	const LatticeConfigOption *opt;
	YamlNode *node;
	GPtrArray *out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);
	g_return_val_if_fail(key != NULL, NULL);

	opt = lattice_config_schema_lookup(key);
	if (opt == NULL || opt->type != LATTICE_CONFIG_TYPE_STRING_LIST)
	{
		g_critical("lattice_config: \"%s\" is not a string-list option", key);
		return g_new0(gchar *, 1);
	}
	out = g_ptr_array_new();
	node = lookup_node(self->root, key);
	if (node != NULL && yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE)
	{
		YamlSequence *seq = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(seq); i++)
		{
			const gchar *t = scalar_text(yaml_sequence_get_element(seq, i));

			if (t != NULL)
				g_ptr_array_add(out, g_strdup(t));
		}
	}
	else if (opt->default_value != NULL && *opt->default_value != '\0')
	{
		g_auto(GStrv) parts = g_strsplit(opt->default_value, ",", -1);

		for (i = 0; parts[i] != NULL; i++)
			g_ptr_array_add(out, g_strdup(g_strstrip(parts[i])));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/* ── writing ─────────────────────────────────────────────────────────── */

/*
 * ensure_parent:
 *
 * Returns (transfer none) the mapping that holds @key's leaf, creating
 * missing section mappings (with their schema doc as a comment) on the way.
 */
static YamlMapping *
ensure_parent(
	LatticeConfig *self,
	const gchar   *key
){
	g_auto(GStrv) parts = g_strsplit(key, ".", -1);
	YamlMapping *mapping;
	GString *path;
	guint i;

	mapping = yaml_node_get_mapping(self->root);
	path = g_string_new(NULL);
	for (i = 0; parts[i] != NULL && parts[i + 1] != NULL; i++)
	{
		YamlNode *child;

		if (path->len > 0)
			g_string_append_c(path, '.');
		g_string_append(path, parts[i]);
		child = yaml_mapping_get_member(mapping, parts[i]);
		if (child == NULL || yaml_node_get_node_type(child) != YAML_NODE_MAPPING)
		{
			g_autoptr(YamlMapping) fresh = yaml_mapping_new();
			g_autoptr(YamlNode) node = yaml_node_new_mapping(fresh);
			const LatticeConfigOption *sec = lattice_config_schema_lookup(path->str);

			if (child != NULL)
			{
				/* Replacing a malformed section keeps its comments. */
				yaml_node_set_leading_comments(node, yaml_node_get_leading_comments(child));
				yaml_node_set_trailing_comment(node, yaml_node_get_trailing_comment(child));
				yaml_node_set_blank_before(node, yaml_node_get_blank_before(child));
			}
			else if (sec != NULL)
			{
				yaml_node_set_blank_before(node, TRUE);
				yaml_node_add_leading_comment(node, sec->doc);
			}
			yaml_mapping_set_member(mapping, parts[i], node);
			child = yaml_mapping_get_member(mapping, parts[i]);
		}
		mapping = yaml_node_get_mapping(child);
	}
	g_string_free(path, TRUE);
	return mapping;
}

/*
 * replace_value:
 *
 * Stores @node at @key, carrying over the comments and blank line of the
 * node it replaces.  yaml-glib's setters drop a node's comments with its
 * old value, so they are copied across here; a new key gets its schema doc
 * as a leading comment instead.
 */
static void
replace_value(
	LatticeConfig *self,
	const gchar   *key,
	YamlNode      *node
){
	YamlMapping *parent;
	YamlNode *old;
	const gchar *leaf;
	const LatticeConfigOption *opt;

	parent = ensure_parent(self, key);
	leaf = strrchr(key, '.');
	leaf = (leaf != NULL) ? leaf + 1 : key;
	old = yaml_mapping_get_member(parent, leaf);
	if (old != NULL)
	{
		yaml_node_set_leading_comments(node, yaml_node_get_leading_comments(old));
		yaml_node_set_trailing_comment(node, yaml_node_get_trailing_comment(old));
		yaml_node_set_blank_before(node, yaml_node_get_blank_before(old));
	}
	else
	{
		opt = lattice_config_schema_lookup(key);
		yaml_node_set_blank_before(node, TRUE);
		if (opt != NULL)
		{
			g_auto(GStrv) lines = g_strsplit(opt->doc, "\n", -1);
			guint i;

			for (i = 0; lines[i] != NULL; i++)
				yaml_node_add_leading_comment(node, lines[i]);
		}
	}
	yaml_mapping_set_member(parent, leaf, node);
	yaml_node_unref(node); /* the mapping took its own reference */
	g_signal_emit(self, signals[SIGNAL_CHANGED], g_quark_from_string(key), key);
}

/*
 * check_option:
 *
 * Validates that @key names a writable option of a compatible type and
 * that @text is acceptable for it.
 */
static gboolean
check_option(
	const gchar        *key,
	LatticeConfigType   type,
	const gchar        *text,
	GError            **error
){
	const LatticeConfigOption *opt;

	opt = lattice_config_schema_lookup(key);
	if (opt == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "unknown option \"%s\"", key);
		return FALSE;
	}
	if (opt->type != type && !(type == LATTICE_CONFIG_TYPE_STRING && opt->type == LATTICE_CONFIG_TYPE_ENUM))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG, "option \"%s\" has a different type", key);
		return FALSE;
	}
	if (text != NULL)
		return lattice_config_option_validate(opt, text, error);
	return TRUE;
}

/**
 * lattice_config_set_string:
 * @self: a #LatticeConfig
 * @key: a string or enum option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the value was valid and stored (not yet saved)
 */
gboolean
lattice_config_set_string(
	LatticeConfig  *self,
	const gchar    *key,
	const gchar    *value,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL && value != NULL, FALSE);

	if (!check_option(key, LATTICE_CONFIG_TYPE_STRING, value, error))
		return FALSE;
	replace_value(self, key, yaml_node_new_string(value));
	return TRUE;
}

/**
 * lattice_config_set_int:
 * @self: a #LatticeConfig
 * @key: an integer option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if the value was in range and stored
 */
gboolean
lattice_config_set_int(
	LatticeConfig  *self,
	const gchar    *key,
	gint64          value,
	GError        **error
){
	g_autofree gchar *text = NULL;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	text = g_strdup_printf("%" G_GINT64_FORMAT, value);
	if (!check_option(key, LATTICE_CONFIG_TYPE_INT, text, error))
		return FALSE;
	replace_value(self, key, yaml_node_new_int(value));
	return TRUE;
}

/**
 * lattice_config_set_boolean:
 * @self: a #LatticeConfig
 * @key: a boolean option key
 * @value: the new value
 * @error: return location for a #GError
 *
 * Returns: %TRUE if stored
 */
gboolean
lattice_config_set_boolean(
	LatticeConfig  *self,
	const gchar    *key,
	gboolean        value,
	GError        **error
){
	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL, FALSE);

	if (!check_option(key, LATTICE_CONFIG_TYPE_BOOLEAN, value ? "true" : "false", error))
		return FALSE;
	replace_value(self, key, yaml_node_new_boolean(value));
	return TRUE;
}

/**
 * lattice_config_set_string_list:
 * @self: a #LatticeConfig
 * @key: a string-list option key
 * @values: (array zero-terminated=1): the new list
 * @error: return location for a #GError
 *
 * Returns: %TRUE if stored
 */
gboolean
lattice_config_set_string_list(
	LatticeConfig       *self,
	const gchar         *key,
	const gchar * const *values,
	GError             **error
){
	g_autoptr(YamlSequence) seq = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(key != NULL && values != NULL, FALSE);

	if (!check_option(key, LATTICE_CONFIG_TYPE_STRING_LIST, NULL, error))
		return FALSE;
	seq = yaml_sequence_new();
	for (i = 0; values[i] != NULL; i++)
		yaml_sequence_add_string_element(seq, values[i]);
	replace_value(self, key, yaml_node_new_sequence(seq));
	return TRUE;
}

/**
 * lattice_config_needs_confirmation:
 * @self: a #LatticeConfig
 * @key: a dotted option key
 * @new_value: the value about to be set, as YAML scalar text ("true",
 *   "all", "42")
 *
 * The security rule every frontend applies before writing: an option
 * flagged %LATTICE_CONFIG_FLAG_SECURITY needs the user's explicit
 * confirmation when the change moves it away from its (secure) schema
 * default.  Moving back to the default never needs confirmation, and
 * neither does taking lines out of a list that is empty by default
 * (@new_value has its entries one to a line).
 *
 * Returns: %TRUE if the frontend must ask before calling the setter
 */
gboolean
lattice_config_needs_confirmation(
	LatticeConfig *self,
	const gchar   *key,
	const gchar   *new_value
){
	const LatticeConfigOption *opt;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), TRUE);
	g_return_val_if_fail(key != NULL, TRUE);

	opt = lattice_config_schema_lookup(key);
	if (opt == NULL || (opt->flags & LATTICE_CONFIG_FLAG_SECURITY) == 0)
		return FALSE;
	if (new_value == NULL)
		return TRUE;
	if (opt->type == LATTICE_CONFIG_TYPE_BOOLEAN)
		return g_ascii_strcasecmp(new_value, opt->default_value) != 0;
	/* a list that is empty by default allows something with each line: one
	 * with nothing in it that is not there already allows no more */
	if (opt->type == LATTICE_CONFIG_TYPE_STRING_LIST && *opt->default_value == '\0')
	{
		g_auto(GStrv) now = lattice_config_get_string_list(self, key);
		g_auto(GStrv) next = g_strsplit(new_value, "\n", -1);
		guint i;

		for (i = 0; next[i] != NULL; i++)
			if (*next[i] != '\0' && (now == NULL || !g_strv_contains((const gchar * const *)now, next[i])))
				return TRUE;
		return FALSE;
	}
	return g_strcmp0(new_value, opt->default_value) != 0;
}

/**
 * lattice_config_to_string:
 * @self: a #LatticeConfig
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the YAML document with comments
 */
gchar *
lattice_config_to_string(
	LatticeConfig  *self,
	GError        **error
){
	g_autoptr(YamlGenerator) gen = NULL;
	gsize len;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), NULL);

	gen = yaml_generator_new();
	yaml_generator_set_emit_comments(gen, TRUE);
	yaml_generator_set_root(gen, self->root);
	return yaml_generator_to_data(gen, &len, error);
}

/* ── saving off the main loop ────────────────────────────────────────── */

typedef struct
{
	gchar *path;      /* the file to write */
	gchar *text;      /* the document */
	gchar *expect;    /* (nullable) the hash the file must still have */
	gchar *base;      /* (nullable) loaded_hash before this save */
	gchar *new_hash;  /* the hash of @text */
	guint  seq;
} SaveJob;

static void
save_job_free(
	gpointer data
){
	SaveJob *job = data;

	g_free(job->path);
	g_free(job->text);
	g_free(job->expect);
	g_free(job->base);
	g_free(job->new_hash);
	g_free(job);
}

/* the I/O thread: the conflict check and the atomic write */
static void
save_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	SaveJob *job = data;
	g_autofree gchar *current = NULL;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	if (job->expect != NULL)
	{
		current = lattice_file_sha256(job->path);
		if (current != NULL && g_strcmp0(current, job->expect) != 0)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
			                        "%s changed on disk since it was loaded; not overwriting it", job->path);
			return;
		}
	}
	if (!lattice_file_write_atomic(job->path, job->text, -1, 0600, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_config_save_async:
 * @self: a #LatticeConfig
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the file is written
 * @user_data: data for @callback
 *
 * lattice_config_save() without blocking: the document is made here (in
 * memory), the conflict check and the write run on lattice's I/O thread,
 * one save after another in the order they were asked for.  Fails, like
 * the blocking form, with %LATTICE_ERROR_CONFLICT when the file was edited
 * on disk since it was loaded.  A frontend calls this after every change.
 */
void
lattice_config_save_async(
	LatticeConfig       *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	SaveJob *job;
	gchar *text;

	g_return_if_fail(LATTICE_IS_CONFIG(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_config_save_async);
	text = lattice_config_to_string(self, &error);
	if (text == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	job = g_new0(SaveJob, 1);
	job->path = g_strdup(self->save_path);
	job->text = text;
	if (self->path != NULL && g_strcmp0(self->path, self->save_path) == 0)
		job->expect = g_strdup(self->loaded_hash);
	job->base = g_strdup(self->loaded_hash);
	job->new_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
	job->seq = ++self->save_seq;

	/* the next save (queued behind this one) expects this text on disk */
	g_free(self->loaded_hash);
	self->loaded_hash = g_strdup(job->new_hash);
	g_task_set_task_data(task, job, save_job_free);
	lattice_io_run_in_thread(task, save_thread);
}

/**
 * lattice_config_save_finish:
 * @self: a #LatticeConfig
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the configuration is on disk
 */
gboolean
lattice_config_save_finish(
	LatticeConfig  *self,
	GAsyncResult   *result,
	GError        **error
){
	SaveJob *job;
	gboolean ok;

	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	job = g_task_get_task_data(G_TASK(result));
	ok = g_task_propagate_boolean(G_TASK(result), error);
	if (job == NULL)
		return ok;
	if (!ok)
	{
		/* the file is not what this save wrote: the next save checks
		 * against what was there before, unless a newer one followed */
		if (job->seq == self->save_seq)
		{
			g_free(self->loaded_hash);
			self->loaded_hash = g_strdup(job->base);
		}
		return FALSE;
	}
	if (g_strcmp0(self->path, job->path) != 0)
	{
		g_free(self->path);
		self->path = g_strdup(job->path);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PATH]);
	}
	return TRUE;
}

/* a save whose caller does not wait: a failure is logged */
static void
on_saved_quietly(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_config_save_finish(LATTICE_CONFIG(source), result, &error))
		g_warning("the configuration was not saved: %s", error->message);
}

/**
 * lattice_config_save_in_background:
 * @self: a #LatticeConfig
 *
 * lattice_config_save_async() for a caller with nothing to do afterwards:
 * a failure is logged as a warning.
 */
void
lattice_config_save_in_background(
	LatticeConfig *self
){
	g_return_if_fail(LATTICE_IS_CONFIG(self));
	lattice_config_save_async(self, NULL, on_saved_quietly, NULL);
}

/**
 * lattice_config_save:
 * @self: a #LatticeConfig
 * @error: return location for a #GError
 *
 * Writes the configuration to the save path atomically with mode 0600.
 * Refuses with %LATTICE_ERROR_CONFLICT if the file was edited on disk
 * since it was loaded, rather than silently discarding that edit.
 *
 * This blocks on the disk: it is for command-line tools and tests.  A
 * frontend uses lattice_config_save_async().
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_config_save(
	LatticeConfig  *self,
	GError        **error
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *current = NULL;

	g_return_val_if_fail(LATTICE_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(error == NULL || *error == NULL, FALSE);

	if (self->path != NULL && g_strcmp0(self->path, self->save_path) == 0)
	{
		current = lattice_file_sha256(self->path);
		if (current != NULL && g_strcmp0(current, self->loaded_hash) != 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
			            "%s changed on disk since it was loaded; not overwriting it", self->path);
			return FALSE;
		}
	}
	text = lattice_config_to_string(self, error);
	if (text == NULL)
		return FALSE;
	if (!lattice_file_write_atomic(self->save_path, text, -1, 0600, error))
		return FALSE;

	/* The written file is now the baseline for the next conflict check. */
	g_free(self->loaded_hash);
	self->loaded_hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, text, -1);
	if (g_strcmp0(self->path, self->save_path) != 0)
	{
		g_free(self->path);
		self->path = g_strdup(self->save_path);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PATH]);
	}
	return TRUE;
}

/* The value at @key as text, for comparing: NULL when the file has none. */
static gchar *
value_text(
	YamlNode    *root,
	const gchar *key
){
	YamlNode *node = lookup_node(root, key);
	YamlSequence *list;
	GString *text;
	guint i;

	if (node == NULL)
		return NULL;
	if (yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return g_strdup(scalar_text(node));
	list = yaml_node_get_sequence(node);
	text = g_string_new("[");
	for (i = 0; i < yaml_sequence_get_length(list); i++)
	{
		const gchar *item = scalar_text(yaml_sequence_get_element(list, i));

		g_string_append(text, item != NULL ? item : "");
		g_string_append_c(text, '\n');
	}
	return g_string_free(text, FALSE);
}

/*
 * lattice_config_adopt_internal:
 *
 * Takes over the values of @fresh (the same file read again, after
 * another program saved it) and announces every option that differs, so
 * what follows ::changed follows the file.  Values set here and not saved
 * yet are given up: the file is what everybody shares.
 */
void
lattice_config_adopt_internal(
	LatticeConfig *self,
	LatticeConfig *fresh
){
	g_autoptr(GPtrArray) changed = g_ptr_array_new();
	YamlNode *root;
	guint i;

	for (i = 0; i < lattice_config_schema_get_n_options(); i++)
	{
		const LatticeConfigOption *opt = lattice_config_schema_get_option(i);
		g_autofree gchar *before = NULL;
		g_autofree gchar *after = NULL;

		if (opt->type == LATTICE_CONFIG_TYPE_SECTION)
			continue;
		before = value_text(self->root, opt->key);
		after = value_text(fresh->root, opt->key);
		if (g_strcmp0(before, after) != 0)
			g_ptr_array_add(changed, (gpointer)opt->key);
	}
	root = self->root;
	self->root = fresh->root;
	fresh->root = root;
	g_free(self->loaded_hash);
	self->loaded_hash = g_strdup(fresh->loaded_hash);
	for (i = 0; i < changed->len; i++)
		g_signal_emit(self, signals[SIGNAL_CHANGED], g_quark_from_string(changed->pdata[i]), changed->pdata[i]);
}
