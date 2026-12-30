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
 *
 * Every client of the daemon has a store of this one file.  So a save
 * never writes what is in memory over it: it reads the file again and
 * changes the rooms that were changed here, each with the time of its
 * change (a room somebody else changed later stays theirs).
 */

#include "lattice.h"
#include "model/lattice-draft-store-private.h"
#include "util/lattice-file-private.h"

#include <glib/gstdio.h>
#include <string.h>
#include <yaml-glib.h>

typedef struct
{
	GRefString *text;     /* shared by the store, what changed and a save under way */
	gint64      updated;
} Draft;

/* What to save of the drafts: the rooms changed here since the last time. */
typedef struct
{
	GHashTable *changes;  /* key -> Draft; the text is NULL for one that went */
	GHashTable *gone;     /* accounts whose drafts go */
	GHashTable *all;      /* every draft in memory: for a file on disk that is damaged */
	gboolean    wipe;     /* nothing that is in the file stays */
	gboolean    forget;   /* drafts are deleted: no file is made for that */
} SaveJob;

struct _LatticeDraftStore
{
	GObject     parent_instance;

	gchar      *path;
	GHashTable *drafts;       /* room id -> Draft */
	gboolean    dirty;
	gboolean    loaded;       /* the file was read (or there was none) */
	gboolean    loading;      /* lattice_draft_store_load_async() in flight */
	gboolean    save_pending; /* a save asked for while loading: done after */
	GHashTable *changed;      /* key -> Draft: changed here and not on disk yet (text NULL: gone) */
	GHashTable *forgotten;    /* accounts deleted here, and their rooms: no draft of them is taken */
	GHashTable *gone;         /* accounts whose drafts the next save takes out of the file */
	gboolean    wipe;         /* the next save leaves only what is in memory */
	gboolean    forget;       /* ...and makes no file when there is none */
	guint       max_bytes;    /* longest draft taken by lattice_draft_store_set() */
};

G_DEFINE_FINAL_TYPE(LatticeDraftStore, lattice_draft_store, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PATH,
	PROP_LOADED,
	PROP_MAX_BYTES,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
draft_free(
	gpointer data
){
	Draft *d;

	d = data;
	g_clear_pointer(&d->text, g_ref_string_release);
	g_free(d);
}

/* A draft of @text, which is shared and not copied (%NULL: one that went). */
static Draft *
draft_new(
	GRefString *text,
	gint64      updated
){
	Draft *d = g_new0(Draft, 1);

	d->text = text != NULL ? g_ref_string_acquire(text) : NULL;
	d->updated = updated;
	return d;
}

static void
lattice_draft_store_finalize(
	GObject *object
){
	LatticeDraftStore *self;

	self = LATTICE_DRAFT_STORE(object);
	g_free(self->path);
	g_hash_table_unref(self->drafts);
	g_hash_table_unref(self->changed);
	g_hash_table_unref(self->forgotten);
	g_hash_table_unref(self->gone);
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
	case PROP_MAX_BYTES:
		g_value_set_uint(value, LATTICE_DRAFT_STORE(object)->max_bytes);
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
	case PROP_MAX_BYTES:
		if (self->max_bytes != g_value_get_uint(value))
		{
			self->max_bytes = g_value_get_uint(value);
			g_object_notify_by_pspec(object, pspec);
		}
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
	/**
	 * LatticeDraftStore:max-bytes:
	 *
	 * The longest draft that lattice_draft_store_set() takes, in bytes.
	 * What is in the file already is read whatever this says.
	 */
	props[PROP_MAX_BYTES] = g_param_spec_uint("max-bytes", NULL, NULL, 1, LATTICE_DRAFT_MAX_BYTES,
	                                          LATTICE_DRAFT_MAX_BYTES,
	                                          G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_draft_store_init(
	LatticeDraftStore *self
){
	self->max_bytes = LATTICE_DRAFT_MAX_BYTES;
	self->drafts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
	self->changed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
	self->forgotten = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->gone = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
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

/* A room or user id: valid UTF-8, no controls, bounded. */
static gboolean
valid_id(
	const gchar *id
){
	const gchar *p;

	if (id == NULL || *id == '\0' || strlen(id) > 255 || !g_utf8_validate(id, -1, NULL))
		return FALSE;
	for (p = id; *p != '\0'; p++)
	{
		if ((guchar)*p < 0x20 || *p == 0x7f)
			return FALSE;
	}
	return TRUE;
}

/*
 * A draft's key, in memory and in the file: "@user:server !room", as two
 * accounts may be in one room.  A user id has no space in it.  A key that
 * is only a room is from before 0.62.0, when drafts had no account.
 */
static gchar *
key_of(
	const gchar *user_id,
	const gchar *room_id
){
	return user_id != NULL ? g_strconcat(user_id, " ", room_id, NULL) : g_strdup(room_id);
}

static gboolean
valid_key(
	const gchar *key
){
	const gchar *space = *key == '@' ? strchr(key, ' ') : NULL;
	g_autofree gchar *user = space != NULL ? g_strndup(key, (gsize)(space - key)) : NULL;

	return valid_id(space != NULL ? space + 1 : key) && (user == NULL || valid_id(user));
}

/* Takes the drafts of the account @user_id out of @drafts. */
static void
remove_account(
	GHashTable  *drafts,
	const gchar *user_id
){
	g_autofree gchar *prefix = g_strconcat(user_id, " ", NULL);
	GHashTableIter it;
	gpointer key;

	g_hash_table_iter_init(&it, drafts);
	while (g_hash_table_iter_next(&it, &key, NULL))
		if (g_str_has_prefix(key, prefix))
			g_hash_table_iter_remove(&it);
}

static gboolean
valid_text(
	const gchar  *text,
	guint         max_bytes,
	GError      **error
){
	if (strlen(text) > max_bytes)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Draft is larger than %u bytes", max_bytes);
		return FALSE;
	}
	if (!g_utf8_validate(text, -1, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Draft is not valid UTF-8");
		return FALSE;
	}
	return TRUE;
}

/* Drops the least recently changed drafts above the caps: how many, and how
 * long together (a file over LATTICE_DRAFT_MAX_FILE would not be read). */
static void
enforce_caps(
	LatticeDraftStore *self
){
	gsize total = 0;
	GHashTableIter all;
	gpointer each;

	g_hash_table_iter_init(&all, self->drafts);
	while (g_hash_table_iter_next(&all, NULL, &each))
		total += g_ref_string_length(((Draft *)each)->text);
	while (g_hash_table_size(self->drafts) > LATTICE_DRAFT_MAX_ROOMS || total > LATTICE_DRAFT_MAX_TOTAL)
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
		total -= g_ref_string_length(oldest->text);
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
	GStatBuf info;
	gsize len;
	guint i;
	guint n;

	g_hash_table_remove_all(self->drafts);
	g_hash_table_remove_all(self->changed);
	self->dirty = FALSE;
	if (!g_file_test(self->path, G_FILE_TEST_EXISTS))
		return TRUE;
	/* not read into memory to find out that it is too much */
	if (g_stat(self->path, &info) == 0 && info.st_size > (goffset)LATTICE_DRAFT_MAX_FILE)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is too large", self->path);
		return FALSE;
	}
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
		if (room == NULL || !valid_key(room) || entry == NULL || yaml_node_get_node_type(entry) != YAML_NODE_MAPPING)
			continue;
		tnode = yaml_mapping_get_member(yaml_node_get_mapping(entry), "text");
		if (tnode == NULL || yaml_node_get_node_type(tnode) != YAML_NODE_SCALAR)
			continue;
		draft = yaml_node_get_scalar(tnode);
		if (draft == NULL || *draft == '\0' || !valid_text(draft, LATTICE_DRAFT_MAX_BYTES, NULL))
			continue;
		d = g_new0(Draft, 1);
		d->text = g_ref_string_new(draft);
		unode = yaml_mapping_get_member(yaml_node_get_mapping(entry), "updated");
		if (unode != NULL && yaml_node_get_node_type(unode) == YAML_NODE_SCALAR &&
		    yaml_node_get_scalar(unode) != NULL)
			d->updated = g_ascii_strtoll(yaml_node_get_scalar(unode), NULL, 10);
		g_hash_table_replace(self->drafts, g_strdup(room), d);
	}
	enforce_caps(self);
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

/* the keys of @drafts, sorted */
static gchar **
list_keys(
	GHashTable *drafts
){
	GPtrArray *keys = g_ptr_array_new();
	GHashTableIter it;
	gpointer key;

	g_hash_table_iter_init(&it, drafts);
	while (g_hash_table_iter_next(&it, &key, NULL))
		g_ptr_array_add(keys, g_strdup(key));
	g_ptr_array_sort_values(keys, (GCompareFunc)strcmp);
	g_ptr_array_add(keys, NULL);
	return (gchar **)g_ptr_array_free(keys, FALSE);
}

/* the file's text: every draft, sorted by room id.  As long as the drafts
 * are: on the I/O thread, not where the user types */
static gchar *
serialize(
	GHashTable *drafts,
	gsize      *len
){
	g_autoptr(GString) out = NULL;
	g_auto(GStrv) rooms = NULL;
	guint i;

	out = g_string_new("# lattice composer drafts: what was typed in a room and not sent.\n"
	                   "# Written by lattice; every value is a double-quoted YAML string.\n"
	                   "drafts:\n");
	rooms = list_keys(drafts);
	if (rooms[0] == NULL)
		g_string_append(out, "  {}\n");
	for (i = 0; rooms[i] != NULL; i++)
	{
		Draft *d;

		d = g_hash_table_lookup(drafts, rooms[i]);
		g_string_append(out, "  ");
		yaml_quote(out, rooms[i]);
		g_string_append(out, ":\n    text: ");
		yaml_quote(out, d->text);
		g_string_append_printf(out, "\n    updated: %" G_GINT64_FORMAT "\n", d->updated);
	}
	*len = out->len;
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static void
save_job_free(
	gpointer data
){
	SaveJob *job = data;

	g_hash_table_unref(job->changes);
	g_hash_table_unref(job->gone);
	g_hash_table_unref(job->all);
	g_free(job);
}

/* Takes what there is to save; it is this job's now.  The texts are shared,
 * so this is quick however long they are. */
static SaveJob *
save_job_new(
	LatticeDraftStore *self
){
	SaveJob *job = g_new0(SaveJob, 1);
	GHashTableIter it;
	gpointer key;
	gpointer value;

	job->all = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
	g_hash_table_iter_init(&it, self->drafts);
	while (g_hash_table_iter_next(&it, &key, &value))
		g_hash_table_insert(job->all, g_strdup(key), draft_new(((Draft *)value)->text, ((Draft *)value)->updated));
	job->changes = self->changed;
	self->changed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, draft_free);
	job->gone = self->gone;
	self->gone = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	job->wipe = self->wipe;
	job->forget = self->forget;
	self->wipe = FALSE;
	self->forget = FALSE;
	self->dirty = FALSE;
	return job;
}

/* It did not get on disk: the next save tries again, except for a room
 * that was changed once more meanwhile. */
static void
save_job_give_back(
	LatticeDraftStore *self,
	SaveJob           *job
){
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&it, job->changes);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		if (g_hash_table_contains(self->changed, key))
			continue;
		g_hash_table_iter_steal(&it);
		g_hash_table_replace(self->changed, key, value);
	}
	g_hash_table_iter_init(&it, job->gone);
	while (g_hash_table_iter_next(&it, &key, NULL))
		g_hash_table_add(self->gone, g_strdup(key));
	self->wipe = self->wipe || job->wipe;
	self->forget = self->forget || job->forget;
	self->dirty = TRUE;
}

/*
 * write_changes:
 *
 * Any thread.  The file as it is now, with the changed rooms on top: the
 * other clients' drafts are in it.  Of two changes of one room the later
 * one stays, and of two in the same second this one.  A damaged file is
 * replaced by the drafts in memory.
 */
static gboolean
write_changes(
	const gchar  *path,
	SaveJob      *job,
	GError      **error
){
	g_autoptr(LatticeDraftStore) file = lattice_draft_store_new(path);
	g_autoptr(GError) damaged = NULL;
	g_autofree gchar *text = NULL;
	gint lock = lattice_file_lock_dir_internal(path);
	GHashTableIter it;
	gpointer key;
	gpointer value;
	gsize length = 0;
	gboolean ok;

	if (job->forget && !g_file_test(path, G_FILE_TEST_EXISTS))
	{
		GHashTableIter left;

		/* only what goes, and nothing is there */
		g_hash_table_iter_init(&left, job->changes);
		while (g_hash_table_iter_next(&left, NULL, &value) && ((Draft *)value)->text == NULL)
			value = NULL;
		if (g_hash_table_size(job->changes) == 0 || value == NULL)
		{
			lattice_file_unlock_dir_internal(lock);
			return TRUE;
		}
	}
	if (load_file(file, &damaged))
	{
		if (job->wipe)
			g_hash_table_remove_all(file->drafts);
		g_hash_table_iter_init(&it, job->gone);
		while (g_hash_table_iter_next(&it, &key, NULL))
			remove_account(file->drafts, key);
		g_hash_table_iter_init(&it, job->changes);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			Draft *change = value;
			Draft *there = g_hash_table_lookup(file->drafts, key);

			if (there != NULL && there->updated > change->updated)
				continue;
			if (change->text == NULL)
			{
				g_hash_table_remove(file->drafts, key);
				continue;
			}
			g_hash_table_replace(file->drafts, g_strdup(key), draft_new(change->text, change->updated));
		}
		enforce_caps(file);
		text = serialize(file->drafts, &length);
		ok = lattice_file_write_atomic(path, text, (gssize)length, 0600, error);
	}
	else if (g_error_matches(damaged, LATTICE_ERROR, LATTICE_ERROR_INVALID))
	{
		g_message("%s; it is written anew", damaged->message);
		text = serialize(job->all, &length);
		ok = lattice_file_write_atomic(path, text, (gssize)length, 0600, error);
	}
	else
	{
		/* it may be fine, only not readable now */
		g_propagate_error(error, g_steal_pointer(&damaged));
		ok = FALSE;
	}
	lattice_file_unlock_dir_internal(lock);
	return ok;
}

/**
 * lattice_draft_store_save:
 * @self: a #LatticeDraftStore
 * @error: return location for a #GError
 *
 * Writes the drafts changed here since the last save into the file, which
 * is read again for it: a draft that another client of the lattice daemon
 * wrote meanwhile stays, and of two changes of one room the later one.  The
 * file has every draft sorted by room id and is written atomically with
 * mode 0600 (the directory is created 0700).  The drafts in memory do not
 * change.  This blocks on the disk: it is for command-line tools and
 * tests; a frontend uses lattice_draft_store_save_async().
 *
 * Returns: %FALSE with %LATTICE_ERROR_IO when the file cannot be written
 */
gboolean
lattice_draft_store_save(
	LatticeDraftStore  *self,
	GError            **error
){
	SaveJob *job;
	gboolean ok;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	job = save_job_new(self);
	ok = write_changes(self->path, job, error);
	if (!ok)
		save_job_give_back(self, job);
	save_job_free(job);
	return ok;
}

/* the I/O thread */
static void
save_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	GError *error = NULL;

	(void)cancellable;
	if (write_changes(LATTICE_DRAFT_STORE(source)->path, data, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/**
 * lattice_draft_store_save_async:
 * @self: a #LatticeDraftStore
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the file is written
 * @user_data: data for @callback
 *
 * lattice_draft_store_save() without blocking: the file is read and written
 * on lattice's I/O thread (saves in order).  Asked for while the file is
 * still being read, the save waits for the read.  A save that was started
 * is not cancelled.
 */
void
lattice_draft_store_save_async(
	LatticeDraftStore   *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(LATTICE_IS_DRAFT_STORE(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_draft_store_save_async);
	if (self->loading)
	{
		self->save_pending = TRUE;
		g_task_return_boolean(task, TRUE);
		return;
	}
	g_task_set_check_cancellable(task, FALSE);
	g_task_set_task_data(task, save_job_new(self), save_job_free);
	lattice_io_run_in_thread(task, save_thread);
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
	SaveJob *job;
	gboolean ok;

	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	job = g_task_get_task_data(G_TASK(result));
	ok = g_task_propagate_boolean(G_TASK(result), error);
	if (!ok && job != NULL)
		save_job_give_back(self, job);
	return ok;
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
	if (read != NULL && !self->wipe)
	{
		/* the file's drafts, except where this session already changed one */
		g_hash_table_iter_init(&it, read->drafts);
		while (g_hash_table_iter_next(&it, &key, &value))
		{
			if (g_hash_table_contains(self->changed, key) || g_hash_table_contains(self->drafts, key))
				continue;
			g_hash_table_iter_steal(&it);
			g_hash_table_replace(self->drafts, key, value);
		}
		/* deleted while the file was being read */
		g_hash_table_iter_init(&it, self->gone);
		while (g_hash_table_iter_next(&it, &key, NULL))
			remove_account(self->drafts, key);
		enforce_caps(self);
	}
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
 * @user_id: (nullable): the account that writes in the room, or %NULL for a
 *   draft of no account
 * @room_id: a room id
 *
 * What @user_id wrote in @room_id and did not send.  A draft from before
 * drafts had an account (lattice 0.61 and older) is given to whichever
 * account asks, until one of them changes it.
 *
 * Returns: (transfer none) (nullable): the draft, or %NULL
 */
const gchar *
lattice_draft_store_get(
	LatticeDraftStore *self,
	const gchar       *user_id,
	const gchar       *room_id
){
	g_autofree gchar *key = NULL;
	Draft *d;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), NULL);
	if (room_id == NULL)
		return NULL;
	key = key_of(user_id, room_id);
	d = g_hash_table_lookup(self->drafts, key);
	if (d == NULL)
		d = g_hash_table_lookup(self->drafts, room_id);
	return (d != NULL) ? d->text : NULL;
}

/* For the next save: the draft at @key became @text (NULL: none) at @at. */
static void
note_change(
	LatticeDraftStore *self,
	const gchar       *key,
	GRefString        *text,
	gint64             at
){
	g_hash_table_replace(self->changed, g_strdup(key), draft_new(text, at));
	self->dirty = TRUE;
}

/* The draft at @key goes.  One that is not known here is another client's,
 * unless the file is still being read. */
static void
drop(
	LatticeDraftStore *self,
	const gchar       *key,
	gint64             now
){
	if (g_hash_table_remove(self->drafts, key) || self->loading)
		note_change(self, key, NULL, now);
}

/**
 * lattice_draft_store_set:
 * @self: a #LatticeDraftStore
 * @user_id: (nullable): the account that writes in the room, or %NULL for a
 *   draft of no account
 * @room_id: a room id
 * @text: (nullable): the draft; %NULL or empty removes it
 * @error: return location for a #GError
 *
 * Sets a draft in memory (lattice_draft_store_save() writes it).  Above
 * %LATTICE_DRAFT_MAX_ROOMS, or %LATTICE_DRAFT_MAX_TOTAL for all of them
 * together, the least recently changed draft is dropped.  A draft of the
 * room that has no account yet becomes this account's.
 *
 * Returns: %FALSE with %LATTICE_ERROR_INVALID for a bad id, text
 *   over #LatticeDraftStore:max-bytes or invalid UTF-8; the old draft stays
 */
gboolean
lattice_draft_store_set(
	LatticeDraftStore  *self,
	const gchar        *user_id,
	const gchar        *room_id,
	const gchar        *text,
	GError            **error
){
	g_autofree gchar *key = NULL;
	Draft *d;
	gint64 now = g_get_real_time() / G_USEC_PER_SEC;

	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), FALSE);
	if (!valid_id(room_id) || (user_id != NULL && (!valid_id(user_id) || *user_id != '@' || strchr(user_id, ' ') != NULL)))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Invalid room or user id for a draft");
		return FALSE;
	}
	key = key_of(user_id, room_id);
	if (text == NULL || *text == '\0')
	{
		drop(self, key, now);
		if (user_id != NULL)
			drop(self, room_id, now);
		return TRUE;
	}
	if (!valid_text(text, self->max_bytes, error))
		return FALSE;
	/* a composer still open in a room whose account was deleted here */
	if (g_hash_table_contains(self->forgotten, user_id != NULL ? user_id : room_id))
		return TRUE;
	/* the room's draft of no account was shown as this one's */
	if (user_id != NULL)
		drop(self, room_id, now);
	d = g_hash_table_lookup(self->drafts, key);
	if (d != NULL && strcmp(d->text, text) == 0)
		return TRUE;
	d = g_new0(Draft, 1);
	d->text = g_ref_string_new(text);
	d->updated = now;
	g_hash_table_replace(self->drafts, g_strdup(key), d);
	note_change(self, key, d->text, now);
	enforce_caps(self);
	return TRUE;
}

/*
 * lattice_draft_store_forget_internal:
 *
 * An account's messages are deleted here, and its drafts with them: its
 * own, and those without an account in @rooms.  They go from the file
 * whatever it says about them (another client may have changed one later):
 * what was typed is not to stay on the disk.
 */
void
lattice_draft_store_forget_internal(
	LatticeDraftStore   *self,
	const gchar         *user_id,
	const gchar * const *rooms,
	gboolean             everything
){
	guint i;

	if (user_id != NULL)
	{
		g_hash_table_add(self->forgotten, g_strdup(user_id));
		g_hash_table_add(self->gone, g_strdup(user_id));
		remove_account(self->drafts, user_id);
		remove_account(self->changed, user_id);
	}
	if (everything)
	{
		g_auto(GStrv) known = lattice_draft_store_list_rooms(self);

		for (i = 0; known != NULL && known[i] != NULL; i++)
			g_hash_table_add(self->forgotten, g_strdup(known[i]));
		g_hash_table_remove_all(self->drafts);
		g_hash_table_remove_all(self->changed);
		self->wipe = TRUE;
	}
	for (i = 0; rooms != NULL && rooms[i] != NULL; i++)
	{
		g_hash_table_add(self->forgotten, g_strdup(rooms[i]));
		g_hash_table_remove(self->drafts, rooms[i]);
		note_change(self, rooms[i], NULL, G_MAXINT64);
	}
	self->forget = TRUE;
	self->dirty = TRUE;
	lattice_draft_store_save_in_background(self);
}

void
lattice_draft_store_remember_internal(
	LatticeDraftStore *self
){
	g_hash_table_remove_all(self->forgotten);
}

/**
 * lattice_draft_store_list_rooms:
 * @self: a #LatticeDraftStore
 *
 * Returns: (transfer full) (array zero-terminated=1): the drafts there are,
 *   sorted: "@user:server !room", or only the room for one of no account
 */
gchar **
lattice_draft_store_list_rooms(
	LatticeDraftStore *self
){
	g_return_val_if_fail(LATTICE_IS_DRAFT_STORE(self), NULL);
	return list_keys(self->drafts);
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
