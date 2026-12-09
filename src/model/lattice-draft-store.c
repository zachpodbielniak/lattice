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
	GHashTable *drafts;       /* room id -> Draft */
	gboolean    dirty;
	gboolean    loaded;       /* the file was read (or there was none) */
	gboolean    loading;      /* lattice_draft_store_load_async() in flight */
	gboolean    save_pending; /* a save asked for while loading: done after */
	GHashTable *touched;      /* rooms changed while loading: the file does not override them */
};

G_DEFINE_FINAL_TYPE(LatticeDraftStore, lattice_draft_store, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PATH,
	PROP_LOADED,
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
	g_hash_table_unref(self->touched);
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
	case PROP_LOADED:
		g_value_set_boolean(value, LATTICE_DRAFT_STORE(object)->loaded);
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
	/**
	 * LatticeDraftStore:loaded:
	 *
	 * Whether the drafts file was read.  A composer bound before that
	 * shows the room's draft when this turns %TRUE.
	 */
	props[PROP_LOADED] = g_param_spec_boolean("loaded", NULL, NULL, FALSE,
	                                          G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_draft_store_init(
	LatticeDraftStore *self
){
	self->drafts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
	self->touched = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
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

static gboolean
load_file(
	LatticeDraftStore  *self,
	GError            **error
);

/**
 * lattice_draft_store_load:
 * @self: a #LatticeDraftStore
 * @error: return location for a #GError
 *
 * Replaces the drafts in memory with the file's.  This reads the disk and
 * blocks: it is for command-line tools and tests; a frontend uses
 * lattice_draft_store_load_async().
 *
 * Returns: %FALSE with %LATTICE_ERROR_IO when the file cannot be read,
 *   %LATTICE_ERROR_INVALID when it is too large or not YAML
 */
gboolean
lattice_draft_store_load(
	LatticeDraftStore  *self,
	GError            **error
){
	gboolean ok;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	ok = load_file(self, error);
	if (!self->loaded)
	{
		self->loaded = TRUE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LOADED]);
	}
	return ok;
}

/* the file into self->drafts (replacing them): any thread, on a store
 * nobody else touches meanwhile */
static gboolean
load_file(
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

/* the file's text: every draft, sorted by room id */
static gchar *
serialize(
	LatticeDraftStore *self,
	gsize             *len
){
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) rooms = NULL;
	guint i;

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
	*len = out->len;
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * lattice_draft_store_save:
 * @self: a #LatticeDraftStore
 * @error: return location for a #GError
 *
 * Writes every draft, sorted by room id, atomically with mode 0600 (the
 * directory is created 0700).  This blocks on the disk: it is for
 * command-line tools and tests; a frontend uses
 * lattice_draft_store_save_async().
 *
 * Returns: %FALSE with %LATTICE_ERROR_IO when the file cannot be written
 */
gboolean
lattice_draft_store_save(
	LatticeDraftStore  *self,
	GError            **error
){
	g_autofree gchar *text = NULL;
	gsize len;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	text = serialize(self, &len);
	if (!lattice_file_write_atomic(self->path, text, (gssize)len, 0600, error))
		return FALSE;
	self->dirty = FALSE;
	return TRUE;
}

static void
on_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	LatticeDraftStore *self = g_task_get_source_object(task);
	GError *error = NULL;

	(void)source;
	if (!lattice_file_write_finish(result, &error))
	{
		/* not on disk: the next save tries again */
		self->dirty = TRUE;
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_draft_store_save_async:
 * @self: a #LatticeDraftStore
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the file is written
 * @user_data: data for @callback
 *
 * lattice_draft_store_save() without blocking: the text is made here, the
 * file written on lattice's I/O thread (saves in order).  Asked for while
 * the file is still being read, the save waits for the read, so drafts on
 * disk are never overwritten by an incomplete set.
 */
void
lattice_draft_store_save_async(
	LatticeDraftStore   *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GBytes) bytes = NULL;
	gchar *text;
	gsize len;

	g_return_if_fail(LATTICE_IS_DRAFT_STORE(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_draft_store_save_async);
	if (self->loading)
	{
		self->save_pending = TRUE;
		g_task_return_boolean(task, TRUE);
		return;
	}
	text = serialize(self, &len);
	bytes = g_bytes_new_take(text, len);
	self->dirty = FALSE;
	lattice_file_write_async(self->path, bytes, 0600, cancellable, on_saved, g_object_ref(task));
}

/**
 * lattice_draft_store_save_finish:
 * @self: a #LatticeDraftStore
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once the drafts are on disk (or queued behind the read)
 */
gboolean
lattice_draft_store_save_finish(
	LatticeDraftStore  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
on_saved_quietly(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_draft_store_save_finish(LATTICE_DRAFT_STORE(source), result, &error))
		g_warning("drafts were not saved: %s", error->message);
}

/**
 * lattice_draft_store_save_in_background:
 * @self: a #LatticeDraftStore
 *
 * Saves when there are unsaved changes, without blocking; a failure is
 * logged and the drafts stay marked unsaved.
 */
void
lattice_draft_store_save_in_background(
	LatticeDraftStore *self
){
	g_return_if_fail(LATTICE_IS_DRAFT_STORE(self));
	if (self->dirty)
		lattice_draft_store_save_async(self, NULL, on_saved_quietly, NULL);
}

/* the I/O thread: the file read into a store of its own */
static void
load_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_autoptr(LatticeDraftStore) read = NULL;
	GError *error = NULL;

	(void)data;
	(void)cancellable;
	read = lattice_draft_store_new(LATTICE_DRAFT_STORE(source)->path);
	if (!load_file(read, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&read), g_object_unref);
}

/**
 * lattice_draft_store_load_async:
 * @self: a #LatticeDraftStore
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the file was read
 * @user_data: data for @callback
 *
 * Reads the drafts file on lattice's I/O thread and adds its drafts; a
 * room whose draft changed in the meantime keeps that change.
 * #LatticeDraftStore:loaded turns %TRUE either way (a file that cannot be
 * read is an error here and leaves the drafts in memory).
 */
void
lattice_draft_store_load_async(
	LatticeDraftStore   *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(LATTICE_IS_DRAFT_STORE(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_draft_store_load_async);
	self->loading = TRUE;
	g_hash_table_remove_all(self->touched);
	lattice_io_run_in_thread(task, load_thread);
}

/**
 * lattice_draft_store_load_finish:
 * @self: a #LatticeDraftStore
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the file was read (or there was none)
 */
gboolean
lattice_draft_store_load_finish(
	LatticeDraftStore  *self,
	GAsyncResult       *result,
	GError            **error
){
	g_autoptr(LatticeDraftStore) read = NULL;
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	read = g_task_propagate_pointer(G_TASK(result), error);
	self->loading = FALSE;
	if (read != NULL)
	{
		/* the file's drafts, except where this session already changed one */
		g_hash_table_iter_init(&it, read->drafts);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			if (g_hash_table_contains(self->touched, key) || g_hash_table_contains(self->drafts, key))
				continue;
			g_hash_table_iter_steal(&it);
			g_hash_table_replace(self->drafts, key, value);
		}
		enforce_room_cap(self);
	}
	g_hash_table_remove_all(self->touched);
	if (!self->loaded)
	{
		self->loaded = TRUE;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LOADED]);
	}
	if (self->save_pending)
	{
		self->save_pending = FALSE;
		self->dirty = TRUE;
		lattice_draft_store_save_in_background(self);
	}
	return read != NULL;
}

/**
 * lattice_draft_store_get_loaded:
 * @self: a #LatticeDraftStore
 *
 * Returns: whether the drafts file was read
 */
gboolean
lattice_draft_store_get_loaded(
	LatticeDraftStore *self
){
	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	return self->loaded;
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
	if (self->loading)
		g_hash_table_add(self->touched, g_strdup(room_id));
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
