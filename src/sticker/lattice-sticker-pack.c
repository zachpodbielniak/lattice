/* lattice-sticker-pack.c - a pack of stickers and custom emoji
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A pack comes from one of two places:
 *
 * - a local directory with an optional `pack.yaml` (parsed with
 *   yaml-glib): every image is size-capped, identified by its magic bytes
 *   and must resolve, symlinks included, inside the pack directory; a
 *   directory without `pack.yaml` is a pack of every image file in it;
 * - MSC2545 JSON (`im.ponies.user_emotes` account data or an
 *   `im.ponies.room_emotes` state event), parsed with json-glib: images
 *   must be `mxc://` URIs with valid shortcodes, anything else is skipped
 *   with a warning.
 *
 * lattice_sticker_pack_to_msc2545_json() builds the content the sync
 * layer will send; uploading and publishing are not lattice's job here.
 */

#include "lattice.h"
#include "sticker/lattice-sticker-private.h"

#include <stdlib.h>
#include <string.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>

/**
 * LatticeStickerPack:
 *
 * A named set of stickers and custom emoji.
 */
struct _LatticeStickerPack
{
	GObject              parent_instance;

	gchar               *id;
	gchar               *display_name;
	gchar               *avatar;
	gchar               *attribution;
	LatticeStickerUsage  usage;
	gchar               *dir;
	GListStore          *stickers;
	GHashTable          *by_shortcode; /* shortcode -> LatticeSticker (borrowed) */
	GPtrArray           *warnings;
	LatticeStickerPackSource source;
	gchar               *room_id;    /* SOURCE_ROOM only */
	gchar               *state_key;  /* SOURCE_ROOM only */
};

G_DEFINE_FINAL_TYPE(LatticeStickerPack, lattice_sticker_pack, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ID,
	PROP_DISPLAY_NAME,
	PROP_AVATAR,
	PROP_USAGE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_sticker_pack_dispose(
	GObject *object
){
	LatticeStickerPack *self;

	self = LATTICE_STICKER_PACK(object);
	if (self->by_shortcode != NULL)
		g_hash_table_remove_all(self->by_shortcode);
	g_clear_object(&self->stickers);
	G_OBJECT_CLASS(lattice_sticker_pack_parent_class)->dispose(object);
}

static void
lattice_sticker_pack_finalize(
	GObject *object
){
	LatticeStickerPack *self;

	self = LATTICE_STICKER_PACK(object);
	g_free(self->id);
	g_free(self->display_name);
	g_free(self->avatar);
	g_free(self->attribution);
	g_free(self->room_id);
	g_free(self->state_key);
	g_free(self->dir);
	g_hash_table_unref(self->by_shortcode);
	g_ptr_array_unref(self->warnings);
	G_OBJECT_CLASS(lattice_sticker_pack_parent_class)->finalize(object);
}

static void
lattice_sticker_pack_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeStickerPack *self;

	self = LATTICE_STICKER_PACK(object);
	switch (prop_id)
	{
	case PROP_ID:
		g_value_set_string(value, self->id);
		break;
	case PROP_DISPLAY_NAME:
		g_value_set_string(value, self->display_name);
		break;
	case PROP_AVATAR:
		g_value_set_string(value, self->avatar);
		break;
	case PROP_USAGE:
		g_value_set_flags(value, self->usage);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_sticker_pack_class_init(
	LatticeStickerPackClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_sticker_pack_dispose;
	object_class->finalize = lattice_sticker_pack_finalize;
	object_class->get_property = lattice_sticker_pack_get_property;

	/**
	 * LatticeStickerPack:id:
	 *
	 * The pack's id: its directory name, or the state key of a room pack.
	 */
	props[PROP_ID] = g_param_spec_string("id", NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeStickerPack:display-name:
	 *
	 * The name shown in pickers.
	 */
	props[PROP_DISPLAY_NAME] = g_param_spec_string("display-name", NULL, NULL, NULL,
	                                               G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeStickerPack:avatar:
	 *
	 * The pack's icon: a local file for local packs, an `mxc://` URI for
	 * Matrix packs, or %NULL.
	 */
	props[PROP_AVATAR] = g_param_spec_string("avatar", NULL, NULL, NULL,
	                                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeStickerPack:usage:
	 *
	 * The default usage of the pack's images.
	 */
	props[PROP_USAGE] = g_param_spec_flags("usage", NULL, NULL, LATTICE_TYPE_STICKER_USAGE,
	                                       LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_sticker_pack_init(
	LatticeStickerPack *self
){
	self->stickers = g_list_store_new(LATTICE_TYPE_STICKER);
	self->by_shortcode = g_hash_table_new(g_str_hash, g_str_equal);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	self->usage = LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER;
}

static void
pack_warn(
	LatticeStickerPack *self,
	const gchar        *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
pack_warn(
	LatticeStickerPack *self,
	const gchar        *format,
	...
){
	va_list args;
	gchar *text;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(self->warnings, text);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

/*
 * lattice_sticker_yaml_quote:
 *
 * @text as a YAML double-quoted scalar: backslash, quote and every
 * control character escaped, so no value can break out of its line.
 */
gchar *
lattice_sticker_yaml_quote(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;

	valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	out = g_string_new("\"");
	for (p = valid; *p != '\0'; p++)
	{
		guchar c = (guchar)*p;

		if (c == '\\' || c == '"')
		{
			g_string_append_c(out, '\\');
			g_string_append_c(out, (gchar)c);
		}
		else if (c < 0x20 || c == 0x7f)
			g_string_append_printf(out, "\\x%02x", c);
		else
			g_string_append_c(out, (gchar)c);
	}
	g_string_append_c(out, '"');
	return g_string_free(out, FALSE);
}

/* a usage list (["sticker", "emoticon"]) as flags; unknown words ignored */
static LatticeStickerUsage
usage_from_strings(
	const gchar * const *words,
	guint                n
){
	LatticeStickerUsage usage;
	guint i;

	usage = LATTICE_STICKER_USAGE_NONE;
	for (i = 0; i < n; i++)
	{
		if (g_strcmp0(words[i], "sticker") == 0)
			usage |= LATTICE_STICKER_USAGE_STICKER;
		else if (g_strcmp0(words[i], "emoticon") == 0)
			usage |= LATTICE_STICKER_USAGE_EMOTICON;
	}
	return usage;
}

/**
 * lattice_sticker_pack_validate_id:
 * @id: a pack id
 * @error: return location for a #GError
 *
 * A pack id is 1 to 64 characters of ASCII letters, digits, `_`, `-` and
 * `.`, not starting with `.`: it names a directory.
 *
 * Returns: %TRUE if @id is valid
 */
gboolean
lattice_sticker_pack_validate_id(
	const gchar  *id,
	GError      **error
){
	gsize len;
	gsize i;

	len = id != NULL ? strlen(id) : 0;
	if (len == 0 || len > 64 || id[0] == '.')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "pack id must be 1 to 64 characters and not start with '.'");
		return FALSE;
	}
	for (i = 0; i < len; i++)
	{
		if (!g_ascii_isalnum(id[i]) && id[i] != '_' && id[i] != '-' && id[i] != '.')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			            "pack id may only contain letters, digits, '_', '-' and '.'");
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lattice_sticker_pack_new:
 * @id: the pack id (see lattice_sticker_pack_validate_id())
 * @display_name: (nullable): the name shown; %NULL uses @id
 * @error: return location for a #GError
 *
 * An empty pack, usage sticker and emoticon.
 *
 * Returns: (transfer full) (nullable): a new #LatticeStickerPack
 */
LatticeStickerPack *
lattice_sticker_pack_new(
	const gchar  *id,
	const gchar  *display_name,
	GError      **error
){
	LatticeStickerPack *self;

	if (!lattice_sticker_pack_validate_id(id, error))
		return NULL;
	self = g_object_new(LATTICE_TYPE_STICKER_PACK, NULL);
	self->id = g_strdup(id);
	self->display_name = display_name != NULL && *display_name != '\0' ?
	                     g_utf8_make_valid(display_name, MIN((gssize)strlen(display_name), 256)) :
	                     g_strdup(id);
	return self;
}

/* ── local packs ─────────────────────────────────────────────────────── */

/*
 * add_local_image:
 *
 * One image of a local pack: resolved inside the pack directory, probed
 * (magic bytes, size cap, dimensions), then added.  Any failure is a
 * warning and the image is skipped.
 */
static void
add_local_image(
	LatticeStickerPack  *self,
	const gchar         *shortcode,
	const gchar         *file,
	const gchar         *body,
	LatticeStickerUsage  usage,
	gint64               max_bytes
){
	g_autoptr(LatticeSticker) sticker = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *mimetype = NULL;
	gint width;
	gint height;
	gint64 size;

	if (g_list_model_get_n_items(G_LIST_MODEL(self->stickers)) >= LATTICE_STICKER_PACK_MAX_IMAGES)
	{
		pack_warn(self, "%s: more than %d images; the rest are ignored", self->id, LATTICE_STICKER_PACK_MAX_IMAGES);
		return;
	}
	sticker = lattice_sticker_new(shortcode, &error);
	if (sticker == NULL)
	{
		pack_warn(self, "%s: %s: %s", self->id, shortcode, error->message);
		return;
	}
	path = lattice_path_resolve_inside(self->dir, file, &error);
	if (path == NULL)
	{
		pack_warn(self, "%s: %s: %s", self->id, shortcode, error->message);
		return;
	}
	if (!lattice_sticker_probe_image(path, max_bytes, &mimetype, &width, &height, &size, &error))
	{
		pack_warn(self, "%s: %s: %s", self->id, shortcode, error->message);
		return;
	}
	lattice_sticker_set_path(sticker, path);
	lattice_sticker_set_body(sticker, body);
	lattice_sticker_set_info(sticker, mimetype, width, height, size);
	lattice_sticker_set_usage(sticker, usage);
	if (!lattice_sticker_pack_add_sticker(self, sticker, &error))
		pack_warn(self, "%s: %s", self->id, error->message);
}

/* a YAML node's text when it is a scalar, else NULL */
static const gchar *
yaml_text(
	YamlNode *node
){
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SCALAR)
		return NULL;
	return yaml_node_get_scalar(node);
}

/* a YAML sequence of words as usage flags; NONE when absent */
static LatticeStickerUsage
yaml_usage(
	YamlNode *node
){
	YamlSequence *seq;
	const gchar *words[4];
	guint n;
	guint i;

	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_SEQUENCE)
		return LATTICE_STICKER_USAGE_NONE;
	seq = yaml_node_get_sequence(node);
	n = 0;
	for (i = 0; i < yaml_sequence_get_length(seq) && n < G_N_ELEMENTS(words); i++)
		words[n++] = yaml_text(yaml_sequence_get_element(seq, i));
	return usage_from_strings(words, n);
}

/*
 * load_manifest:
 *
 * pack.yaml: display_name, avatar, attribution, usage, and images, a
 * mapping of shortcode to { file, body, usage }.
 */
static gboolean
load_manifest(
	LatticeStickerPack  *self,
	const gchar         *manifest,
	gint64               max_bytes,
	GError             **error
){
	static const gchar * const known[] = { "display_name", "avatar", "attribution", "usage", "images", NULL };
	g_autoptr(YamlParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *text = NULL;
	YamlMapping *map;
	YamlNode *root;
	YamlNode *images;
	LatticeStickerUsage usage;
	const gchar *name;
	gsize len;
	guint i;

	if (!g_file_get_contents(manifest, &text, &len, &local) || len > 64 * 1024 ||
	    memchr(text, '\0', len) != NULL || !g_utf8_validate(text, (gssize)len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: %s is unreadable, too large or not text",
		            self->id, LATTICE_STICKER_PACK_MANIFEST);
		return FALSE;
	}
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: %s: %s", self->id,
		            LATTICE_STICKER_PACK_MANIFEST, local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: %s must be a mapping", self->id,
		            LATTICE_STICKER_PACK_MANIFEST);
		return FALSE;
	}
	map = yaml_node_get_mapping(root);
	for (i = 0; i < yaml_mapping_get_size(map); i++)
	{
		const gchar *key = yaml_mapping_get_key(map, i);

		if (key == NULL || !g_strv_contains(known, key))
			pack_warn(self, "%s: %s: unknown key \"%s\" ignored", self->id, LATTICE_STICKER_PACK_MANIFEST,
			          key != NULL ? key : "");
	}

	name = yaml_text(yaml_mapping_get_member(map, "display_name"));
	if (name != NULL && *name != '\0')
	{
		g_free(self->display_name);
		self->display_name = g_utf8_make_valid(name, MIN((gssize)strlen(name), 256));
	}
	name = yaml_text(yaml_mapping_get_member(map, "attribution"));
	if (name != NULL)
		self->attribution = g_utf8_make_valid(name, MIN((gssize)strlen(name), 1024));
	usage = yaml_usage(yaml_mapping_get_member(map, "usage"));
	if (usage != LATTICE_STICKER_USAGE_NONE)
		self->usage = usage;

	images = yaml_mapping_get_member(map, "images");
	if (images != NULL && yaml_node_get_node_type(images) == YAML_NODE_MAPPING)
	{
		YamlMapping *imap = yaml_node_get_mapping(images);

		for (i = 0; i < yaml_mapping_get_size(imap); i++)
		{
			const gchar *shortcode = yaml_mapping_get_key(imap, i);
			YamlNode *entry = yaml_mapping_get_value(imap, i);
			YamlMapping *emap;
			const gchar *file;

			if (entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
			{
				pack_warn(self, "%s: image \"%s\" must be a mapping", self->id, shortcode != NULL ? shortcode : "");
				continue;
			}
			emap = yaml_node_get_mapping(entry);
			file = yaml_text(yaml_mapping_get_member(emap, "file"));
			if (shortcode == NULL || file == NULL)
			{
				pack_warn(self, "%s: image \"%s\" has no file", self->id, shortcode != NULL ? shortcode : "");
				continue;
			}
			add_local_image(self, shortcode, file, yaml_text(yaml_mapping_get_member(emap, "body")),
			                yaml_usage(yaml_mapping_get_member(emap, "usage")), max_bytes);
		}
	}
	else if (images != NULL && yaml_node_get_node_type(images) != YAML_NODE_NULL)
		pack_warn(self, "%s: images must be a mapping", self->id);

	/* the avatar is an image of the pack directory like any other */
	if (yaml_text(yaml_mapping_get_member(map, "avatar")) != NULL)
	{
		g_autofree gchar *path = NULL;

		path = lattice_path_resolve_inside(self->dir, yaml_text(yaml_mapping_get_member(map, "avatar")), &local);
		if (path != NULL && lattice_sticker_probe_image(path, max_bytes, NULL, NULL, NULL, NULL, &local))
			self->avatar = g_steal_pointer(&path);
		else
			pack_warn(self, "%s: avatar: %s", self->id, local != NULL ? local->message : "invalid");
	}
	return TRUE;
}

/*
 * shortcode_from_file:
 *
 * A shortcode from a file name: the name without its extension, every
 * character a shortcode cannot hold replaced by '_'.
 */
static gchar *
shortcode_from_file(
	const gchar *name
){
	gchar *code;
	gchar *dot;
	gchar *p;

	code = g_strdup(name);
	dot = strrchr(code, '.');
	if (dot != NULL && dot != code)
		*dot = '\0';
	for (p = code; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-' && *p != '+' && *p != '.')
			*p = '_';
	}
	if (strlen(code) > LATTICE_STICKER_SHORTCODE_MAX)
		code[LATTICE_STICKER_SHORTCODE_MAX] = '\0';
	return code;
}

/*
 * load_plain_dir:
 *
 * No pack.yaml: every acceptable image file in the directory, in name
 * order, shortcodes from file names.
 */
static void
load_plain_dir(
	LatticeStickerPack *self,
	gint64              max_bytes
){
	g_autoptr(GDir) dir = NULL;
	g_autoptr(GPtrArray) names = NULL;
	const gchar *name;
	guint i;

	dir = g_dir_open(self->dir, 0, NULL);
	if (dir == NULL)
		return;
	names = g_ptr_array_new_with_free_func(g_free);
	while ((name = g_dir_read_name(dir)) != NULL && names->len < LATTICE_STICKER_PACK_MAX_IMAGES * 2)
	{
		if (name[0] != '.')
			g_ptr_array_add(names, g_strdup(name));
	}
	g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
	for (i = 0; i < names->len; i++)
	{
		g_autofree gchar *full = g_build_filename(self->dir, g_ptr_array_index(names, i), NULL);
		g_autofree gchar *code = NULL;

		if (!g_file_test(full, G_FILE_TEST_IS_REGULAR))
			continue;
		code = shortcode_from_file(g_ptr_array_index(names, i));
		add_local_image(self, code, g_ptr_array_index(names, i), NULL, LATTICE_STICKER_USAGE_NONE, max_bytes);
	}
}

/**
 * lattice_sticker_pack_new_from_dir:
 * @dir: a pack directory
 * @max_image_bytes: the size cap per image (`stickers.max_size_kb` in
 *   bytes)
 * @error: return location for a #GError
 *
 * Loads a local pack.  The id is the directory's name.  Images that are
 * oversized, not PNG/JPEG/GIF/WebP by their magic bytes, or that resolve
 * outside @dir are skipped and listed in
 * lattice_sticker_pack_get_warnings().  Fails for an invalid directory
 * name or an unreadable `pack.yaml`.
 *
 * Returns: (transfer full) (nullable): the pack
 */
LatticeStickerPack *
lattice_sticker_pack_new_from_dir(
	const gchar  *dir,
	gint64        max_image_bytes,
	GError      **error
){
	g_autofree gchar *base = NULL;

	g_return_val_if_fail(dir != NULL, NULL);
	base = g_path_get_basename(dir);
	return lattice_sticker_pack_load_dir(dir, base, max_image_bytes, error);
}

/*
 * lattice_sticker_pack_load_dir:
 *
 * lattice_sticker_pack_new_from_dir() with the id given rather than taken
 * from the directory's name (import reads from a directory of any name).
 */
LatticeStickerPack *
lattice_sticker_pack_load_dir(
	const gchar  *dir,
	const gchar  *id,
	gint64        max_image_bytes,
	GError      **error
){
	g_autoptr(LatticeStickerPack) self = NULL;
	g_autofree gchar *manifest = NULL;
	gchar *real;

	real = realpath(dir, NULL);
	if (real == NULL || !g_file_test(real, G_FILE_TEST_IS_DIR))
	{
		free(real);
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s: not a directory", dir);
		return NULL;
	}
	self = lattice_sticker_pack_new(id, NULL, error);
	if (self == NULL)
	{
		free(real);
		return NULL;
	}
	self->dir = g_strdup(real);
	free(real);

	manifest = g_build_filename(self->dir, LATTICE_STICKER_PACK_MANIFEST, NULL);
	if (g_file_test(manifest, G_FILE_TEST_EXISTS))
	{
		g_autofree gchar *resolved = NULL;

		resolved = lattice_path_resolve_inside(self->dir, LATTICE_STICKER_PACK_MANIFEST, error);
		if (resolved == NULL || !load_manifest(self, resolved, max_image_bytes, error))
			return NULL;
	}
	else
		load_plain_dir(self, max_image_bytes);
	return g_steal_pointer(&self);
}

/* ── MSC2545 ─────────────────────────────────────────────────────────── */

/* a JSON array of usage words as flags */
static LatticeStickerUsage
json_usage(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;
	JsonArray *array;
	const gchar *words[4];
	guint n;
	guint i;

	node = object != NULL ? json_object_get_member(object, member) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_ARRAY(node))
		return LATTICE_STICKER_USAGE_NONE;
	array = json_node_get_array(node);
	n = 0;
	for (i = 0; i < json_array_get_length(array) && n < G_N_ELEMENTS(words); i++)
	{
		JsonNode *item = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(item) && json_node_get_value_type(item) == G_TYPE_STRING)
			words[n++] = json_node_get_string(item);
	}
	return usage_from_strings(words, n);
}

/* a string member, or NULL */
static const gchar *
json_string(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	node = object != NULL ? json_object_get_member(object, member) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

/* an integer member clamped to 0..max, or 0 */
static gint64
json_int(
	JsonObject  *object,
	const gchar *member,
	gint64       max
){
	JsonNode *node;

	node = object != NULL ? json_object_get_member(object, member) : NULL;
	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_INT64)
		return 0;
	return CLAMP(json_node_get_int(node), 0, max);
}

/**
 * lattice_sticker_pack_new_from_msc2545_json:
 * @id: the pack id (for a room pack, its state key; "user" for the
 *   personal pack)
 * @json: the event content of `im.ponies.user_emotes` or
 *   `im.ponies.room_emotes`
 * @error: return location for a #GError
 *
 * Parses an MSC2545 image pack.  The content must be a JSON object of at
 * most %LATTICE_STICKER_PACK_JSON_MAX_BYTES; `images` must be an object.
 * Each image needs a valid shortcode and an `mxc://` `url`: images with
 * anything else (an `http(s)://` URL, a bad shortcode) are skipped and
 * listed in lattice_sticker_pack_get_warnings(), as is a non-mxc avatar.
 *
 * Returns: (transfer full) (nullable): the pack
 */
LatticeStickerPack *
lattice_sticker_pack_new_from_msc2545_json(
	const gchar  *id,
	const gchar  *json,
	GError      **error
){
	g_autoptr(LatticeStickerPack) self = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(GList) members = NULL;
	JsonObject *root;
	JsonObject *pack;
	JsonObject *images;
	JsonNode *node;
	LatticeStickerUsage usage;
	GList *l;

	g_return_val_if_fail(json != NULL, NULL);

	if (strlen(json) > LATTICE_STICKER_PACK_JSON_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "image pack JSON is too large");
		return NULL;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "image pack: %s", local->message);
		return NULL;
	}
	node = json_parser_get_root(parser);
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "image pack must be a JSON object");
		return NULL;
	}
	root = json_node_get_object(node);

	/* "pack": display name, avatar, usage, attribution (all optional) */
	pack = NULL;
	node = json_object_get_member(root, "pack");
	if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
		pack = json_node_get_object(node);
	self = lattice_sticker_pack_new(id, json_string(pack, "display_name"), error);
	if (self == NULL)
		return NULL;
	usage = json_usage(pack, "usage");
	if (usage != LATTICE_STICKER_USAGE_NONE)
		self->usage = usage;
	if (json_string(pack, "attribution") != NULL)
		self->attribution = g_utf8_make_valid(json_string(pack, "attribution"),
		                                      MIN((gssize)strlen(json_string(pack, "attribution")), 1024));
	if (json_string(pack, "avatar_url") != NULL)
	{
		if (lattice_sticker_validate_mxc_uri(json_string(pack, "avatar_url"), NULL))
			self->avatar = g_strdup(json_string(pack, "avatar_url"));
		else
			pack_warn(self, "%s: avatar_url is not an mxc:// URI; ignored", self->id);
	}

	/* "images": shortcode -> { url, body, info, usage } */
	node = json_object_get_member(root, "images");
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "image pack has no \"images\" object");
		return NULL;
	}
	images = json_node_get_object(node);
	members = json_object_get_members(images);
	for (l = members; l != NULL; l = l->next)
	{
		const gchar *shortcode = l->data;
		g_autoptr(LatticeSticker) sticker = NULL;
		g_autoptr(GError) why = NULL;
		JsonNode *entry = json_object_get_member(images, shortcode);
		JsonObject *image;
		JsonObject *info;

		if (g_list_model_get_n_items(G_LIST_MODEL(self->stickers)) >= LATTICE_STICKER_PACK_MAX_IMAGES)
		{
			pack_warn(self, "%s: more than %d images; the rest are ignored", self->id,
			          LATTICE_STICKER_PACK_MAX_IMAGES);
			break;
		}
		if (entry == NULL || !JSON_NODE_HOLDS_OBJECT(entry))
		{
			pack_warn(self, "%s: image entry is not an object; skipped", self->id);
			continue;
		}
		image = json_node_get_object(entry);
		sticker = lattice_sticker_new(shortcode, &why);
		if (sticker == NULL || !lattice_sticker_set_url(sticker, json_string(image, "url"), &why) ||
		    lattice_sticker_get_url(sticker) == NULL)
		{
			pack_warn(self, "%s: image skipped: %s", self->id, why != NULL ? why->message : "no url");
			continue;
		}
		lattice_sticker_set_body(sticker, json_string(image, "body"));
		info = NULL;
		node = json_object_get_member(image, "info");
		if (node != NULL && JSON_NODE_HOLDS_OBJECT(node))
			info = json_node_get_object(node);
		lattice_sticker_set_info(sticker, json_string(info, "mimetype"),
		                         (gint)json_int(info, "w", LATTICE_STICKER_MAX_DIMENSION),
		                         (gint)json_int(info, "h", LATTICE_STICKER_MAX_DIMENSION),
		                         json_int(info, "size", G_MAXINT64));
		lattice_sticker_set_usage(sticker, json_usage(image, "usage"));
		if (!lattice_sticker_pack_add_sticker(self, sticker, &why))
			pack_warn(self, "%s: %s", self->id, why->message);
	}
	return g_steal_pointer(&self);
}

/* usage flags as a JSON array */
static void
add_usage(
	JsonBuilder         *builder,
	LatticeStickerUsage  usage
){
	json_builder_set_member_name(builder, "usage");
	json_builder_begin_array(builder);
	if (usage & LATTICE_STICKER_USAGE_EMOTICON)
		json_builder_add_string_value(builder, "emoticon");
	if (usage & LATTICE_STICKER_USAGE_STICKER)
		json_builder_add_string_value(builder, "sticker");
	json_builder_end_array(builder);
}

/**
 * lattice_sticker_pack_to_msc2545_json:
 * @self: a #LatticeStickerPack
 * @error: return location for a #GError
 *
 * Builds the MSC2545 event content for this pack, for
 * `im.ponies.user_emotes` account data or an `im.ponies.room_emotes`
 * state event.  Every image must have an `mxc://` URI (upload local
 * images first): otherwise fails with %LATTICE_ERROR_FAILED naming it.
 * A local avatar is left out.
 *
 * Returns: (transfer full) (nullable): the JSON text
 */
gchar *
lattice_sticker_pack_to_msc2545_json(
	LatticeStickerPack  *self,
	GError             **error
){
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);

	n = g_list_model_get_n_items(G_LIST_MODEL(self->stickers));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(G_LIST_MODEL(self->stickers), i);

		if (lattice_sticker_get_url(sticker) == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			            "sticker \"%s\" has no mxc:// URI; upload it first", lattice_sticker_get_shortcode(sticker));
			return NULL;
		}
	}

	builder = json_builder_new();
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "pack");
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "display_name");
	json_builder_add_string_value(builder, self->display_name);
	if (self->avatar != NULL && lattice_sticker_validate_mxc_uri(self->avatar, NULL))
	{
		json_builder_set_member_name(builder, "avatar_url");
		json_builder_add_string_value(builder, self->avatar);
	}
	if (self->attribution != NULL)
	{
		json_builder_set_member_name(builder, "attribution");
		json_builder_add_string_value(builder, self->attribution);
	}
	add_usage(builder, self->usage);
	json_builder_end_object(builder);

	json_builder_set_member_name(builder, "images");
	json_builder_begin_object(builder);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(G_LIST_MODEL(self->stickers), i);

		json_builder_set_member_name(builder, lattice_sticker_get_shortcode(sticker));
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "url");
		json_builder_add_string_value(builder, lattice_sticker_get_url(sticker));
		json_builder_set_member_name(builder, "body");
		json_builder_add_string_value(builder, lattice_sticker_get_body(sticker));
		if (lattice_sticker_get_mimetype(sticker) != NULL || lattice_sticker_get_width(sticker) > 0)
		{
			json_builder_set_member_name(builder, "info");
			json_builder_begin_object(builder);
			if (lattice_sticker_get_mimetype(sticker) != NULL)
			{
				json_builder_set_member_name(builder, "mimetype");
				json_builder_add_string_value(builder, lattice_sticker_get_mimetype(sticker));
			}
			if (lattice_sticker_get_width(sticker) > 0 && lattice_sticker_get_height(sticker) > 0)
			{
				json_builder_set_member_name(builder, "w");
				json_builder_add_int_value(builder, lattice_sticker_get_width(sticker));
				json_builder_set_member_name(builder, "h");
				json_builder_add_int_value(builder, lattice_sticker_get_height(sticker));
			}
			if (lattice_sticker_get_size(sticker) > 0)
			{
				json_builder_set_member_name(builder, "size");
				json_builder_add_int_value(builder, lattice_sticker_get_size(sticker));
			}
			json_builder_end_object(builder);
		}
		if (lattice_sticker_get_usage(sticker) != LATTICE_STICKER_USAGE_NONE)
			add_usage(builder, lattice_sticker_get_usage(sticker));
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);

	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/* usage flags as a YAML flow list */
static void
append_yaml_usage(
	GString             *out,
	const gchar         *indent,
	LatticeStickerUsage  usage
){
	g_string_append_printf(out, "%susage: [", indent);
	if (usage & LATTICE_STICKER_USAGE_STICKER)
		g_string_append(out, "\"sticker\"");
	if ((usage & LATTICE_STICKER_USAGE_STICKER) && (usage & LATTICE_STICKER_USAGE_EMOTICON))
		g_string_append(out, ", ");
	if (usage & LATTICE_STICKER_USAGE_EMOTICON)
		g_string_append(out, "\"emoticon\"");
	g_string_append(out, "]\n");
}

/**
 * lattice_sticker_pack_to_yaml:
 * @self: a #LatticeStickerPack
 *
 * The pack as a local `pack.yaml`: image files by their base name (a
 * local pack keeps its images beside the manifest).  Images without a
 * local file are left out.  Every value is quoted and escaped.
 *
 * Returns: (transfer full): the YAML text
 */
gchar *
lattice_sticker_pack_to_yaml(
	LatticeStickerPack *self
){
	g_autofree gchar *name = NULL;
	GString *out;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);

	out = g_string_new("# pack.yaml - a lattice sticker pack (docs/stickers/index.org)\n");
	name = lattice_sticker_yaml_quote(self->display_name);
	g_string_append_printf(out, "display_name: %s\n", name);
	if (self->avatar != NULL && !g_str_has_prefix(self->avatar, "mxc://"))
	{
		g_autofree gchar *base = g_path_get_basename(self->avatar);
		g_autofree gchar *quoted = lattice_sticker_yaml_quote(base);

		g_string_append_printf(out, "avatar: %s\n", quoted);
	}
	if (self->attribution != NULL)
	{
		g_autofree gchar *quoted = lattice_sticker_yaml_quote(self->attribution);

		g_string_append_printf(out, "attribution: %s\n", quoted);
	}
	append_yaml_usage(out, "", self->usage);
	g_string_append(out, "images:\n");
	n = g_list_model_get_n_items(G_LIST_MODEL(self->stickers));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(G_LIST_MODEL(self->stickers), i);
		g_autofree gchar *base = NULL;
		g_autofree gchar *file = NULL;
		g_autofree gchar *body = NULL;

		if (lattice_sticker_get_path(sticker) == NULL)
			continue;
		base = g_path_get_basename(lattice_sticker_get_path(sticker));
		file = lattice_sticker_yaml_quote(base);
		body = lattice_sticker_yaml_quote(lattice_sticker_get_body(sticker));
		/* shortcodes are validated to [A-Za-z0-9_+.-]: safe as plain keys */
		g_string_append_printf(out, "  %s:\n    file: %s\n    body: %s\n",
		                       lattice_sticker_get_shortcode(sticker), file, body);
		if (lattice_sticker_get_usage(sticker) != LATTICE_STICKER_USAGE_NONE)
			append_yaml_usage(out, "    ", lattice_sticker_get_usage(sticker));
	}
	return g_string_free(out, FALSE);
}

/* ── accessors ───────────────────────────────────────────────────────── */

/**
 * lattice_sticker_pack_get_id:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none): the pack id
 */
const gchar *
lattice_sticker_pack_get_id(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->id;
}

/**
 * lattice_sticker_pack_get_display_name:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none): the name shown in pickers
 */
const gchar *
lattice_sticker_pack_get_display_name(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->display_name;
}

/**
 * lattice_sticker_pack_get_avatar:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none) (nullable): a local file or an `mxc://` URI
 */
const gchar *
lattice_sticker_pack_get_avatar(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->avatar;
}

/**
 * lattice_sticker_pack_set_avatar:
 * @self: a #LatticeStickerPack
 * @avatar: (nullable): an `mxc://` URI (anything else is ignored), or
 *   %NULL to clear it
 */
void
lattice_sticker_pack_set_avatar(
	LatticeStickerPack *self,
	const gchar        *avatar
){
	g_return_if_fail(LATTICE_IS_STICKER_PACK(self));
	if (avatar != NULL && !lattice_sticker_validate_mxc_uri(avatar, NULL))
		return;
	g_free(self->avatar);
	self->avatar = g_strdup(avatar);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_AVATAR]);
}

/**
 * lattice_sticker_pack_get_attribution:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none) (nullable): who made the pack
 */
const gchar *
lattice_sticker_pack_get_attribution(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->attribution;
}

/**
 * lattice_sticker_pack_get_usage:
 * @self: a #LatticeStickerPack
 *
 * Returns: the default usage of the pack's images
 */
LatticeStickerUsage
lattice_sticker_pack_get_usage(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), LATTICE_STICKER_USAGE_NONE);
	return self->usage;
}

/**
 * lattice_sticker_pack_set_usage:
 * @self: a #LatticeStickerPack
 * @usage: the default usage (%LATTICE_STICKER_USAGE_NONE means both)
 */
void
lattice_sticker_pack_set_usage(
	LatticeStickerPack  *self,
	LatticeStickerUsage  usage
){
	g_return_if_fail(LATTICE_IS_STICKER_PACK(self));
	usage &= LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER;
	self->usage = usage != LATTICE_STICKER_USAGE_NONE ? usage :
	              LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_USAGE]);
}

/**
 * lattice_sticker_pack_get_dir:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none) (nullable): the directory of a local pack
 */
const gchar *
lattice_sticker_pack_get_dir(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->dir;
}

/**
 * lattice_sticker_pack_get_stickers:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none): a #GListModel of #LatticeSticker, in pack order
 */
GListModel *
lattice_sticker_pack_get_stickers(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return G_LIST_MODEL(self->stickers);
}

/**
 * lattice_sticker_pack_lookup:
 * @self: a #LatticeStickerPack
 * @shortcode: a shortcode
 *
 * Returns: (transfer none) (nullable): the sticker with @shortcode
 */
LatticeSticker *
lattice_sticker_pack_lookup(
	LatticeStickerPack *self,
	const gchar        *shortcode
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return shortcode != NULL ? g_hash_table_lookup(self->by_shortcode, shortcode) : NULL;
}

/**
 * lattice_sticker_pack_add_sticker:
 * @self: a #LatticeStickerPack
 * @sticker: a sticker not in any pack yet
 * @error: return location for a #GError
 *
 * Returns: %TRUE if added; a duplicate shortcode is refused
 */
gboolean
lattice_sticker_pack_add_sticker(
	LatticeStickerPack  *self,
	LatticeSticker      *sticker,
	GError             **error
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_STICKER(sticker), FALSE);

	if (g_hash_table_contains(self->by_shortcode, lattice_sticker_get_shortcode(sticker)))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "shortcode \"%s\" is already in pack %s",
		            lattice_sticker_get_shortcode(sticker), self->id);
		return FALSE;
	}
	lattice_sticker_set_pack_id(sticker, self->id);
	g_list_store_append(self->stickers, sticker);
	g_hash_table_insert(self->by_shortcode, (gpointer)lattice_sticker_get_shortcode(sticker), sticker);
	return TRUE;
}

/**
 * lattice_sticker_pack_get_sticker_usage:
 * @self: a #LatticeStickerPack
 * @sticker: one of its stickers
 *
 * Returns: the sticker's effective usage: its own, else the pack's
 */
LatticeStickerUsage
lattice_sticker_pack_get_sticker_usage(
	LatticeStickerPack *self,
	LatticeSticker     *sticker
){
	LatticeStickerUsage own;

	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), LATTICE_STICKER_USAGE_NONE);
	g_return_val_if_fail(LATTICE_IS_STICKER(sticker), LATTICE_STICKER_USAGE_NONE);
	own = lattice_sticker_get_usage(sticker);
	return own != LATTICE_STICKER_USAGE_NONE ? own : self->usage;
}

/**
 * lattice_sticker_pack_get_warnings:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer full) (array zero-terminated=1): what was skipped
 *   while loading the pack, and why
 */
gchar **
lattice_sticker_pack_get_warnings(
	LatticeStickerPack *self
){
	GStrvBuilder *builder;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; i < self->warnings->len; i++)
		g_strv_builder_add(builder, g_ptr_array_index(self->warnings, i));
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

/* ── where a pack comes from ─────────────────────────────────────────── */

static const GEnumValue source_values[] = {
	{ LATTICE_STICKER_PACK_SOURCE_LOCAL, "LATTICE_STICKER_PACK_SOURCE_LOCAL", "local" },
	{ LATTICE_STICKER_PACK_SOURCE_USER, "LATTICE_STICKER_PACK_SOURCE_USER", "user" },
	{ LATTICE_STICKER_PACK_SOURCE_ROOM, "LATTICE_STICKER_PACK_SOURCE_ROOM", "room" },
	{ LATTICE_STICKER_PACK_SOURCE_BUILTIN, "LATTICE_STICKER_PACK_SOURCE_BUILTIN", "builtin" },
	{ 0, NULL, NULL }
};

/**
 * lattice_sticker_pack_source_get_type:
 *
 * Returns: the #GType of #LatticeStickerPackSource
 */
GType
lattice_sticker_pack_source_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeStickerPackSource"),
		                                              source_values));
	return (GType)id;
}

/**
 * lattice_sticker_pack_get_source:
 * @self: a #LatticeStickerPack
 *
 * Returns: where the pack comes from (local packs and parsed JSON are
 *   %LATTICE_STICKER_PACK_SOURCE_LOCAL until an account says otherwise)
 */
LatticeStickerPackSource
lattice_sticker_pack_get_source(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), LATTICE_STICKER_PACK_SOURCE_LOCAL);
	return self->source;
}

/**
 * lattice_sticker_pack_get_room_id:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none) (nullable): the room a room pack is published
 *   in, or %NULL
 */
const gchar *
lattice_sticker_pack_get_room_id(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->room_id;
}

/**
 * lattice_sticker_pack_get_state_key:
 * @self: a #LatticeStickerPack
 *
 * Returns: (transfer none) (nullable): the state key of a room pack
 *   (often empty), or %NULL
 */
const gchar *
lattice_sticker_pack_get_state_key(
	LatticeStickerPack *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(self), NULL);
	return self->state_key;
}

/*
 * lattice_sticker_pack_set_source_internal:
 *
 * Records where an account found the pack (the user's account data, or
 * a room's state with its state key).
 */
void
lattice_sticker_pack_set_source_internal(
	LatticeStickerPack       *self,
	LatticeStickerPackSource  source,
	const gchar              *room_id,
	const gchar              *state_key
){
	g_return_if_fail(LATTICE_IS_STICKER_PACK(self));
	self->source = source;
	g_free(self->room_id);
	g_free(self->state_key);
	self->room_id = g_strdup(room_id);
	self->state_key = g_strdup(state_key);
}
