/* lattice-draft-store.c - unsent composer text per room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What was in a composer when the room was left, kept across restarts in
 * $XDG_STATE_HOME/lattice/drafts.yaml:
 *
 *     drafts:
 *       "!room:example.org":
 *         text: "half a thought\nand a second line"
 *         updated: 1765100000
 *
 * Drafts are message content, so the file is written like the config:
 * atomically (lattice_file_write_atomic()), mode 0600, in a 0700
 * directory.  Every value is a double-quoted YAML scalar with every
 * control and line-break character escaped, so any text round-trips
 * byte for byte.  The file, each draft and the number of rooms are all
 * capped; a damaged file is reported, never half-loaded silently.
 */

#include "lattice.h"

#include <string.h>
#include <yaml-glib.h>

typedef struct
{
	gchar  *text;
	gint64  updated;
} Draft;

struct _LatticeDraftStore
{
	GObject     parent_instance;

	gchar      *path;
	GHashTable *drafts; /* room id -> Draft */
	gboolean    dirty;
};

G_DEFINE_FINAL_TYPE(LatticeDraftStore, lattice_draft_store, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PATH,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
draft_free(
	gpointer data
){
	Draft *d;

	d = data;
	g_free(d->text);
	g_free(d);
}

static void
lattice_draft_store_finalize(
	GObject *object
){
	LatticeDraftStore *self;

	self = LATTICE_DRAFT_STORE(object);
	g_free(self->path);
	g_hash_table_unref(self->drafts);
	G_OBJECT_CLASS(lattice_draft_store_parent_class)->finalize(object);
}

static void
lattice_draft_store_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	switch (prop_id)
	{
	case PROP_PATH:
		g_value_set_string(value, LATTICE_DRAFT_STORE(object)->path);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_draft_store_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeDraftStore *self;

	self = LATTICE_DRAFT_STORE(object);
	switch (prop_id)
	{
	case PROP_PATH:
		g_free(self->path);
		self->path = (g_value_get_string(value) != NULL && *g_value_get_string(value) != '\0')
		             ? g_value_dup_string(value) : lattice_draft_store_get_default_path();
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_draft_store_class_init(
	LatticeDraftStoreClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_draft_store_finalize;
	object_class->get_property = lattice_draft_store_get_property;
	object_class->set_property = lattice_draft_store_set_property;

	/**
	 * LatticeDraftStore:path:
	 *
	 * The drafts file.
	 */
	props[PROP_PATH] = g_param_spec_string("path", NULL, NULL, NULL,
	                                       G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_draft_store_init(
	LatticeDraftStore *self
){
	self->drafts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
}

/**
 * lattice_draft_store_get_default_path:
 *
 * Returns: (transfer full): `$XDG_STATE_HOME/lattice/drafts.yaml`
 */
gchar *
lattice_draft_store_get_default_path(void)
{
	return g_build_filename(g_get_user_state_dir(), "lattice", "drafts.yaml", NULL);
}

/**
 * lattice_draft_store_new:
 * @path: (nullable): the drafts file; %NULL for the default
 *
 * Creates an empty store; call lattice_draft_store_load() to read the
 * file.
 *
 * Returns: (transfer full): a new store
 */
LatticeDraftStore *
lattice_draft_store_new(
	const gchar *path
){
	return g_object_new(LATTICE_TYPE_DRAFT_STORE, "path", path, NULL);
}

/**
 * lattice_draft_store_get_path:
 * @self: a #LatticeDraftStore
 *
 * Returns: (transfer none): the drafts file
 */
const gchar *
lattice_draft_store_get_path(
	LatticeDraftStore *self
){
	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), NULL);
	return self->path;
}

/* A room id as a key: valid UTF-8, no controls, bounded. */
static gboolean
valid_room_id(
	const gchar *room_id
){
	const gchar *p;

	if (room_id == NULL || *room_id == '\0' || strlen(room_id) > 255 || !g_utf8_validate(room_id, -1, NULL))
		return FALSE;
	for (p = room_id; *p != '\0'; p++)
	{
		if ((guchar)*p < 0x20 || *p == 0x7f)
			return FALSE;
	}
	return TRUE;
}

static gboolean
valid_text(
	const gchar  *text,
	GError      **error
){
	if (strlen(text) > LATTICE_DRAFT_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Draft is larger than %d bytes",
		            LATTICE_DRAFT_MAX_BYTES);
		return FALSE;
	}
	if (!g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Draft is not valid UTF-8");
		return FALSE;
	}
	return TRUE;
}

/* Drops the least recently changed drafts above the room cap. */
static void
enforce_room_cap(
	LatticeDraftStore *self
){
	while (g_hash_table_size(self->drafts) > LATTICE_DRAFT_MAX_ROOMS)
	{
		GHashTableIter it;
		gpointer key;
		gpointer value;
		const gchar *oldest_key;
		Draft *oldest;

		oldest_key = NULL;
		oldest = NULL;
		g_hash_table_iter_init(&it, self->drafts);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			Draft *d;

			d = value;
			/* ties broken by room id so the outcome is deterministic */
			if (oldest == NULL || d->updated < oldest->updated ||
			    (d->updated == oldest->updated && strcmp(key, oldest_key) < 0))
			{
				oldest = d;
				oldest_key = key;
			}
		}
		g_hash_table_remove(self->drafts, oldest_key);
	}
}

/**
 * lattice_draft_store_load:
 * @self: a #LatticeDraftStore
 * @error: return location for a #GError
 *
 * Replaces the drafts in memory with the file's.  A missing file is an
 * empty store.  Entries that are not well-formed (a non-string text, an
 * oversized or invalid draft, a bad room id) are skipped.
 *
 * Returns: %FALSE with %LATTICE_ERROR_IO when the file cannot be read,
 *   %LATTICE_ERROR_INVALID when it is too large or not YAML
 */
gboolean
lattice_draft_store_load(
	LatticeDraftStore  *self,
	GError            **error
){
	g_autofree gchar *text = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(YamlParser) parser = NULL;
	YamlNode *root;
	YamlNode *node;
	YamlMapping *mapping;
	gsize len;
	guint i;
	guint n;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	g_hash_table_remove_all(self->drafts);
	self->dirty = FALSE;
	if (!g_file_test(self->path, G_FILE_TEST_EXISTS))
		return TRUE;
	if (!g_file_get_contents(self->path, &text, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "Cannot read %s: %s", self->path, local->message);
		return FALSE;
	}
	if (len > LATTICE_DRAFT_MAX_FILE || memchr(text, '\0', len) != NULL || !g_utf8_validate(text, len, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "%s is too large or not UTF-8 text", self->path);
		return FALSE;
	}
	if (len == 0)
		return TRUE;
	parser = yaml_parser_new();
	if (!yaml_parser_load_from_data(parser, text, (gssize)len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is not valid YAML: %s", self->path,
		            local->message);
		return FALSE;
	}
	root = yaml_parser_get_root(parser);
	if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
		return TRUE;
	node = yaml_mapping_get_member(yaml_node_get_mapping(root), "drafts");
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return TRUE;
	mapping = yaml_node_get_mapping(node);
	n = yaml_mapping_get_size(mapping);
	for (i = 0; i < n; i++)
	{
		const gchar *room;
		YamlNode *entry;
		YamlNode *tnode;
		YamlNode *unode;
		const gchar *draft;
		Draft *d;

		room = yaml_mapping_get_key(mapping, i);
		entry = yaml_mapping_get_value(mapping, i);
		if (!valid_room_id(room) || entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
			continue;
		tnode = yaml_mapping_get_member(yaml_node_get_mapping(entry), "text");
		if (tnode == NULL || yaml_node_get_node_type(tnode) != YAML_NODE_SCALAR)
			continue;
		draft = yaml_node_get_scalar(tnode);
		if (draft == NULL || *draft == '\0' || !valid_text(draft, NULL))
			continue;
		d = g_new0(Draft, 1);
		d->text = g_strdup(draft);
		unode = yaml_mapping_get_member(yaml_node_get_mapping(entry), "updated");
		if (unode != NULL && yaml_node_get_node_type(unode) == YAML_NODE_SCALAR &&
		    yaml_node_get_scalar(unode) != NULL)
			d->updated = g_ascii_strtoll(yaml_node_get_scalar(unode), NULL, 10);
		g_hash_table_replace(self->drafts, g_strdup(room), d);
	}
	enforce_room_cap(self);
	return TRUE;
}

/*
 * yaml_quote:
 *
 * A double-quoted YAML scalar: backslash, quote, every C0 control, DEL,
 * and the Unicode line breaks NEL, LS and PS escaped, so the parser can
 * never fold or reinterpret any of it.
 */
static void
yaml_quote(
	GString     *out,
	const gchar *text
){
	const gchar *p;

	g_string_append_c(out, '"');
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c;

		c = g_utf8_get_char(p);
		switch (c)
		{
		case '\\':
			g_string_append(out, "\\\\");
			break;
		case '"':
			g_string_append(out, "\\\"");
			break;
		case '\n':
			g_string_append(out, "\\n");
			break;
		case '\t':
			g_string_append(out, "\\t");
			break;
		case '\r':
			g_string_append(out, "\\r");
			break;
		case 0x85:
			g_string_append(out, "\\N");
			break;
		case 0x2028:
			g_string_append(out, "\\L");
			break;
		case 0x2029:
			g_string_append(out, "\\P");
			break;
		default:
			if (c < 0x20 || c == 0x7f || (c >= 0x80 && c < 0xa0) || c == 0xfeff)
				g_string_append_printf(out, "\\u%04x", c);
			else
				g_string_append_len(out, p, g_utf8_next_char(p) - p);
		}
	}
	g_string_append_c(out, '"');
}

/**
 * lattice_draft_store_save:
 * @self: a #LatticeDraftStore
 * @error: return location for a #GError
 *
 * Writes every draft, sorted by room id, atomically with mode 0600 (the
 * directory is created 0700).
 *
 * Returns: %FALSE with %LATTICE_ERROR_IO when the file cannot be written
 */
gboolean
lattice_draft_store_save(
	LatticeDraftStore  *self,
	GError            **error
){
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) rooms = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	out = g_string_new("# lattice composer drafts: what was typed in a room and not sent.\n"
	                   "# Written by lattice; every value is a double-quoted YAML string.\n"
	                   "drafts:\n");
	rooms = lattice_draft_store_list_rooms(self);
	if (rooms[0] == NULL)
		g_string_append(out, "  {}\n");
	for (i = 0; rooms[i] != NULL; i++)
	{
		Draft *d;

		d = g_hash_table_lookup(self->drafts, rooms[i]);
		g_string_append(out, "  ");
		yaml_quote(out, rooms[i]);
		g_string_append(out, ":\n    text: ");
		yaml_quote(out, d->text);
		g_string_append_printf(out, "\n    updated: %" G_GINT64_FORMAT "\n", d->updated);
	}
	if (!lattice_file_write_atomic(self->path, out->str, (gssize)out->len, 0600, error))
		return FALSE;
	self->dirty = FALSE;
	return TRUE;
}

/**
 * lattice_draft_store_get:
 * @self: a #LatticeDraftStore
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the draft, or %NULL
 */
const gchar *
lattice_draft_store_get(
	LatticeDraftStore *self,
	const gchar       *room_id
){
	Draft *d;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), NULL);
	if (room_id == NULL)
		return NULL;
	d = g_hash_table_lookup(self->drafts, room_id);
	return (d != NULL) ? d->text : NULL;
}

/**
 * lattice_draft_store_set:
 * @self: a #LatticeDraftStore
 * @room_id: a room id
 * @text: (nullable): the draft; %NULL or empty removes it
 * @error: return location for a #GError
 *
 * Sets a draft in memory (lattice_draft_store_save() writes it).  Above
 * %LATTICE_DRAFT_MAX_ROOMS the least recently changed draft is dropped.
 *
 * Returns: %FALSE with %LATTICE_ERROR_INVALID for a bad room id, text
 *   over %LATTICE_DRAFT_MAX_BYTES or invalid UTF-8; the old draft stays
 */
gboolean
lattice_draft_store_set(
	LatticeDraftStore  *self,
	const gchar        *room_id,
	const gchar        *text,
	GError            **error
){
	Draft *d;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	if (!valid_room_id(room_id))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Invalid room id for a draft");
		return FALSE;
	}
	if (text == NULL || *text == '\0')
	{
		if (g_hash_table_remove(self->drafts, room_id))
			self->dirty = TRUE;
		return TRUE;
	}
	if (!valid_text(text, error))
		return FALSE;
	d = g_hash_table_lookup(self->drafts, room_id);
	if (d != NULL && strcmp(d->text, text) == 0)
		return TRUE;
	d = g_new0(Draft, 1);
	d->text = g_strdup(text);
	d->updated = g_get_real_time() / G_USEC_PER_SEC;
	g_hash_table_replace(self->drafts, g_strdup(room_id), d);
	self->dirty = TRUE;
	enforce_room_cap(self);
	return TRUE;
}

/**
 * lattice_draft_store_list_rooms:
 * @self: a #LatticeDraftStore
 *
 * Returns: (transfer full) (array zero-terminated=1): the rooms with a
 *   draft, sorted
 */
gchar **
lattice_draft_store_list_rooms(
	LatticeDraftStore *self
){
	GPtrArray *rooms;
	GHashTableIter it;
	gpointer key;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), NULL);
	rooms = g_ptr_array_new();
	g_hash_table_iter_init(&it, self->drafts);
	while (g_hash_table_iter_next(&it, &key, NULL))
		g_ptr_array_add(rooms, g_strdup(key));
	g_ptr_array_sort_values(rooms, (GCompareFunc)strcmp);
	g_ptr_array_add(rooms, NULL);
	return (gchar **)g_ptr_array_free(rooms, FALSE);
}

/**
 * lattice_draft_store_get_dirty:
 * @self: a #LatticeDraftStore
 *
 * Returns: whether there are changes not yet saved
 */
gboolean
lattice_draft_store_get_dirty(
	LatticeDraftStore *self
){
	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	return self->dirty;
}
