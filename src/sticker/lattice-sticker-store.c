/* lattice-sticker-store.c - every sticker pack lattice knows, and search
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The store is owned by LatticeApp (lattice_app_get_stickers()).  It holds
 * local packs, loaded lazily from $XDG_DATA_HOME/lattice/stickers and each
 * entry of stickers.dirs (first id wins), and Matrix packs the sync layer
 * adds with lattice_sticker_store_add_pack().  It imports packs from a
 * directory or, when built with libarchive (ARCHIVE=1), a .zip, and
 * answers shortcode completion queries.
 *
 * Import never trusts its source: every image is re-read, re-probed
 * (magic bytes, size cap, dimensions) and written under a name lattice
 * chooses (`<shortcode>.<ext>`) into a private staging directory, with a
 * freshly generated pack.yaml; only then is the staging directory renamed
 * into place.  A .zip is read entry by entry: only regular files, no
 * absolute paths or `..`, at most LATTICE_STICKER_PACK_MAX_IMAGES entries,
 * each within the size cap and all within a total cap, so an archive
 * cannot write outside the staging directory or exhaust the disk.
 */

#include "lattice.h"
#include "sticker/lattice-sticker-private.h"

#include <errno.h>
#include <string.h>
#include <glib/gstdio.h>

#ifdef LATTICE_HAVE_ARCHIVE
#include <archive.h>
#include <archive_entry.h>
#endif

/* the most a .zip import may unpack in total */
#define IMPORT_TOTAL_MAX_BYTES (G_GINT64_CONSTANT(64) * 1024 * 1024)

/**
 * LatticeStickerStore:
 *
 * The sticker packs lattice knows: local ones and Matrix ones.
 */
struct _LatticeStickerStore
{
	GObject         parent_instance;

	LatticeConfig  *config;
	gchar          *user_dir; /* NULL: $XDG_DATA_HOME/lattice/stickers */
	GListStore     *packs;
	GPtrArray      *warnings;
	gboolean        loaded;
	gboolean        loading;  /* lattice_sticker_store_load_async() in flight */
};

enum
{
	STORE_SIGNAL_LOADED,
	STORE_N_SIGNALS
};

static guint store_signals[STORE_N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeStickerStore, lattice_sticker_store, G_TYPE_OBJECT)

static void
lattice_sticker_store_dispose(
	GObject *object
){
	LatticeStickerStore *self;

	self = LATTICE_STICKER_STORE(object);
	g_clear_object(&self->packs);
	g_clear_object(&self->config);
	G_OBJECT_CLASS(lattice_sticker_store_parent_class)->dispose(object);
}

static void
lattice_sticker_store_finalize(
	GObject *object
){
	LatticeStickerStore *self;

	self = LATTICE_STICKER_STORE(object);
	g_free(self->user_dir);
	g_ptr_array_unref(self->warnings);
	G_OBJECT_CLASS(lattice_sticker_store_parent_class)->finalize(object);
}

static void
lattice_sticker_store_class_init(
	LatticeStickerStoreClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_sticker_store_dispose;
	object_class->finalize = lattice_sticker_store_finalize;

	/**
	 * LatticeStickerStore::loaded:
	 * @self: the store
	 *
	 * The local packs were (re)loaded: a picker shows them now.
	 */
	store_signals[STORE_SIGNAL_LOADED] = g_signal_new("loaded", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                                  NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_sticker_store_init(
	LatticeStickerStore *self
){
	self->packs = g_list_store_new(LATTICE_TYPE_STICKER_PACK);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
}

/**
 * lattice_sticker_store_new:
 * @config: (nullable): the configuration (`stickers.*`); %NULL for defaults
 *
 * A store with no packs loaded yet; local packs load on the first
 * lattice_sticker_store_load() (LatticeApp calls it lazily).
 *
 * Returns: (transfer full): a new #LatticeStickerStore
 */
LatticeStickerStore *
lattice_sticker_store_new(
	LatticeConfig *config
){
	LatticeStickerStore *self;

	self = g_object_new(LATTICE_TYPE_STICKER_STORE, NULL);
	self->config = config != NULL ? g_object_ref(config) : lattice_config_new();
	return self;
}

/**
 * lattice_sticker_store_get_max_image_bytes:
 * @self: a #LatticeStickerStore
 *
 * Returns: the per-image size cap, `stickers.max_size_kb` in bytes
 */
gint64
lattice_sticker_store_get_max_image_bytes(
	LatticeStickerStore *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), 0);
	return lattice_config_get_int(self->config, "stickers.max_size_kb") * 1024;
}

/**
 * lattice_sticker_store_get_user_dir:
 * @self: a #LatticeStickerStore
 *
 * Returns: (transfer full): where imported packs go,
 *   `$XDG_DATA_HOME/lattice/stickers` unless overridden
 */
gchar *
lattice_sticker_store_get_user_dir(
	LatticeStickerStore *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	if (self->user_dir != NULL)
		return g_strdup(self->user_dir);
	return g_build_filename(g_get_user_data_dir(), "lattice", "stickers", NULL);
}

/**
 * lattice_sticker_store_set_user_dir:
 * @self: a #LatticeStickerStore
 * @dir: (nullable): the user pack directory, %NULL for the default
 *
 * Overrides the user pack directory (tests, portable installs).  Takes
 * effect at the next load or import.
 */
void
lattice_sticker_store_set_user_dir(
	LatticeStickerStore *self,
	const gchar         *dir
){
	g_return_if_fail(LATTICE_IS_STICKER_STORE(self));
	g_free(self->user_dir);
	self->user_dir = g_strdup(dir);
}

/**
 * lattice_sticker_store_get_search_path:
 * @self: a #LatticeStickerStore
 *
 * Returns: (transfer full) (array zero-terminated=1): the directories
 *   holding local packs: the user directory, then `stickers.dirs`
 */
gchar **
lattice_sticker_store_get_search_path(
	LatticeStickerStore *self
){
	g_auto(GStrv) configured = NULL;
	GStrvBuilder *builder;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	builder = g_strv_builder_new();
	g_strv_builder_take(builder, lattice_sticker_store_get_user_dir(self));
	configured = lattice_config_get_string_list(self->config, "stickers.dirs");
	for (i = 0; configured != NULL && configured[i] != NULL; i++)
	{
		if (*configured[i] != '\0')
			g_strv_builder_take(builder, lattice_path_expand(configured[i]));
	}
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

static void
store_warn(
	LatticeStickerStore *self,
	const gchar         *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
store_warn(
	LatticeStickerStore *self,
	const gchar         *format,
	...
){
	va_list args;
	gchar *text;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(self->warnings, text);
}

/* the index of the pack with @id, or -1 */
static gint
find_pack(
	LatticeStickerStore *self,
	const gchar         *id
){
	guint n;
	guint i;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->packs));
	for (i = 0; id != NULL && i < n; i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(G_LIST_MODEL(self->packs), i);

		if (strcmp(lattice_sticker_pack_get_id(pack), id) == 0)
			return (gint)i;
	}
	return -1;
}

/* every warning a pack collected, into the store's list */
static void
collect_pack_warnings(
	LatticeStickerStore *self,
	LatticeStickerPack  *pack
){
	g_auto(GStrv) warnings = NULL;
	guint i;

	warnings = lattice_sticker_pack_get_warnings(pack);
	for (i = 0; warnings[i] != NULL; i++)
		g_ptr_array_add(self->warnings, g_strdup(warnings[i]));
}

/* what a read of the local packs found: any thread */
typedef struct
{
	GPtrArray *packs;     /* LatticeStickerPack, search order */
	GPtrArray *warnings;  /* gchar* */
	gchar    **path;
	gint64     max_bytes;
} LocalRead;

static void
local_read_free(
	gpointer data
){
	LocalRead *read = data;

	g_clear_pointer(&read->packs, g_ptr_array_unref);
	g_clear_pointer(&read->warnings, g_ptr_array_unref);
	g_strfreev(read->path);
	g_free(read);
}

static LocalRead *
local_read_new(
	LatticeStickerStore *self
){
	LocalRead *read;

	read = g_new0(LocalRead, 1);
	read->packs = g_ptr_array_new_with_free_func(g_object_unref);
	read->warnings = g_ptr_array_new_with_free_func(g_free);
	read->path = lattice_sticker_store_get_search_path(self);
	read->max_bytes = lattice_sticker_store_get_max_image_bytes(self);
	return read;
}

/*
 * read_local:
 *
 * Every pack directory on the search path, read and checked (manifests,
 * every image probed).  Blocks on the disk: a worker thread, or a caller
 * that may block.  Touches nothing but @read.
 */
static void
read_local(
	LocalRead *read
){
	guint i;

	for (i = 0; read->path[i] != NULL; i++)
	{
		g_autoptr(GDir) dir = NULL;
		g_autoptr(GPtrArray) names = NULL;
		const gchar *name;
		guint j;

		dir = g_dir_open(read->path[i], 0, NULL);
		if (dir == NULL)
			continue;
		names = g_ptr_array_new_with_free_func(g_free);
		while ((name = g_dir_read_name(dir)) != NULL)
		{
			if (name[0] != '.')
				g_ptr_array_add(names, g_strdup(name));
		}
		g_ptr_array_sort_values(names, (GCompareFunc)g_strcmp0);
		for (j = 0; j < names->len; j++)
		{
			g_autofree gchar *full = g_build_filename(read->path[i], g_ptr_array_index(names, j), NULL);
			g_autoptr(GError) error = NULL;
			LatticeStickerPack *pack;

			if (!g_file_test(full, G_FILE_TEST_IS_DIR))
				continue;
			pack = lattice_sticker_pack_new_from_dir(full, read->max_bytes, &error);
			if (pack == NULL)
			{
				g_ptr_array_add(read->warnings, g_strdup(error->message));
				continue;
			}
			g_ptr_array_add(read->packs, pack);
		}
	}
}

/*
 * apply_local:
 *
 * The read packs in place of the local packs loaded before (Matrix packs
 * kept); the first pack with a given id wins.  Main loop, no disk access.
 */
static void
apply_local(
	LatticeStickerStore *self,
	LocalRead           *read
){
	guint i;

	/* drop the local packs, keep the Matrix ones */
	for (i = g_list_model_get_n_items(G_LIST_MODEL(self->packs)); i > 0; i--)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(G_LIST_MODEL(self->packs), i - 1);

		if (lattice_sticker_pack_get_dir(pack) != NULL)
			g_list_store_remove(self->packs, i - 1);
	}
	g_ptr_array_set_size(self->warnings, 0);
	self->loaded = TRUE;
	for (i = 0; i < read->warnings->len; i++)
		g_ptr_array_add(self->warnings, g_strdup(g_ptr_array_index(read->warnings, i)));
	for (i = 0; i < read->packs->len; i++)
	{
		LatticeStickerPack *pack = g_ptr_array_index(read->packs, i);

		collect_pack_warnings(self, pack);
		if (find_pack(self, lattice_sticker_pack_get_id(pack)) >= 0)
		{
			store_warn(self, "%s: pack id \"%s\" already loaded; skipped", lattice_sticker_pack_get_dir(pack),
			           lattice_sticker_pack_get_id(pack));
			continue;
		}
		g_list_store_append(self->packs, pack);
	}
}

/**
 * lattice_sticker_store_load:
 * @self: a #LatticeStickerStore
 *
 * (Re)loads every local pack on the search path, replacing the local
 * packs loaded before; Matrix packs added with
 * lattice_sticker_store_add_pack() are kept.  The first pack with a given
 * id wins.  Skipped images and packs are listed in
 * lattice_sticker_store_get_warnings().
 *
 * This reads every pack and probes every image, blocking: it is for
 * command-line tools and tests.  A frontend uses
 * lattice_sticker_store_load_async().
 */
void
lattice_sticker_store_load(
	LatticeStickerStore *self
){
	LocalRead *read;

	g_return_if_fail(LATTICE_IS_STICKER_STORE(self));
	read = local_read_new(self);
	read_local(read);
	apply_local(self, read);
	local_read_free(read);
	g_signal_emit(self, store_signals[STORE_SIGNAL_LOADED], 0);
}

static void
load_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	read_local(data);
	g_task_return_boolean(task, TRUE);
}

/**
 * lattice_sticker_store_load_async:
 * @self: a #LatticeStickerStore
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async) (nullable): called once the packs are in
 * @user_data: data for @callback
 *
 * lattice_sticker_store_load() with the reading (directories, manifests,
 * every image probed) on a worker thread; the packs are swapped in on the
 * main loop, then ::loaded.  A second call while one runs joins it.
 */
void
lattice_sticker_store_load_async(
	LatticeStickerStore *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(LATTICE_IS_STICKER_STORE(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_sticker_store_load_async);
	g_task_set_task_data(task, local_read_new(self), local_read_free);
	self->loading = TRUE;
	g_task_run_in_thread(task, load_thread);
}

/**
 * lattice_sticker_store_load_finish:
 * @self: a #LatticeStickerStore
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Swaps the packs read in (main loop) and emits ::loaded.
 *
 * Returns: %TRUE
 */
gboolean
lattice_sticker_store_load_finish(
	LatticeStickerStore  *self,
	GAsyncResult         *result,
	GError              **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	self->loading = FALSE;
	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;
	apply_local(self, g_task_get_task_data(G_TASK(result)));
	g_signal_emit(self, store_signals[STORE_SIGNAL_LOADED], 0);
	return TRUE;
}

/**
 * lattice_sticker_store_is_loading:
 * @self: a #LatticeStickerStore
 *
 * Returns: %TRUE while lattice_sticker_store_load_async() reads
 */
gboolean
lattice_sticker_store_is_loading(
	LatticeStickerStore *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), FALSE);
	return self->loading;
}

/**
 * lattice_sticker_store_is_loaded:
 * @self: a #LatticeStickerStore
 *
 * Returns: %TRUE once lattice_sticker_store_load() ran
 */
gboolean
lattice_sticker_store_is_loaded(
	LatticeStickerStore *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), FALSE);
	return self->loaded;
}

/**
 * lattice_sticker_store_get_warnings:
 * @self: a #LatticeStickerStore
 *
 * Returns: (transfer full) (array zero-terminated=1): what the last load
 *   skipped, and why
 */
gchar **
lattice_sticker_store_get_warnings(
	LatticeStickerStore *self
){
	GStrvBuilder *builder;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; i < self->warnings->len; i++)
		g_strv_builder_add(builder, g_ptr_array_index(self->warnings, i));
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

/**
 * lattice_sticker_store_get_packs:
 * @self: a #LatticeStickerStore
 *
 * Returns: (transfer none): a #GListModel of #LatticeStickerPack
 */
GListModel *
lattice_sticker_store_get_packs(
	LatticeStickerStore *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	return G_LIST_MODEL(self->packs);
}

/**
 * lattice_sticker_store_lookup_pack:
 * @self: a #LatticeStickerStore
 * @id: a pack id
 *
 * Returns: (transfer none) (nullable): the pack with @id
 */
LatticeStickerPack *
lattice_sticker_store_lookup_pack(
	LatticeStickerStore *self,
	const gchar         *id
){
	LatticeStickerPack *pack;
	gint index;

	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	index = find_pack(self, id);
	if (index < 0)
		return NULL;
	pack = g_list_model_get_item(G_LIST_MODEL(self->packs), (guint)index);
	g_object_unref(pack); /* the store keeps it alive */
	return pack;
}

/**
 * lattice_sticker_store_add_pack:
 * @self: a #LatticeStickerStore
 * @pack: a pack, typically from lattice_sticker_pack_new_from_msc2545_json()
 * @error: return location for a #GError
 *
 * Returns: %TRUE if added; an id already present is refused with
 *   %LATTICE_ERROR_CONFLICT
 */
gboolean
lattice_sticker_store_add_pack(
	LatticeStickerStore  *self,
	LatticeStickerPack   *pack,
	GError              **error
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_STICKER_PACK(pack), FALSE);

	if (find_pack(self, lattice_sticker_pack_get_id(pack)) >= 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "a pack with id \"%s\" already exists",
		            lattice_sticker_pack_get_id(pack));
		return FALSE;
	}
	g_list_store_append(self->packs, pack);
	return TRUE;
}

/**
 * lattice_sticker_store_remove_pack:
 * @self: a #LatticeStickerStore
 * @id: a pack id
 *
 * Forgets a pack (files on disk are left alone).
 *
 * Returns: %TRUE if a pack was removed
 */
gboolean
lattice_sticker_store_remove_pack(
	LatticeStickerStore *self,
	const gchar         *id
){
	gint index;

	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), FALSE);
	index = find_pack(self, id);
	if (index < 0)
		return FALSE;
	g_list_store_remove(self->packs, (guint)index);
	return TRUE;
}

/* ── import ──────────────────────────────────────────────────────────── */

/**
 * lattice_sticker_store_can_import_zip:
 *
 * Returns: %TRUE if this build imports `.zip` packs (`ARCHIVE=1`)
 */
gboolean
lattice_sticker_store_can_import_zip(void)
{
#ifdef LATTICE_HAVE_ARCHIVE
	return TRUE;
#else
	return FALSE;
#endif
}

/*
 * remove_tree:
 *
 * Deletes a staging directory lattice created: files and directories,
 * never following a symlink (a link is unlinked, not its target).
 */
static void
remove_tree(
	const gchar *path
){
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	GStatBuf st;

	if (g_lstat(path, &st) != 0)
		return;
	if (!S_ISDIR(st.st_mode))
	{
		g_unlink(path);
		return;
	}
	dir = g_dir_open(path, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		remove_tree(child);
	}
	/* Windows removes no folder that is still being read */
	g_clear_pointer(&dir, g_dir_close);
	g_rmdir(path);
}

/* a file extension for an image mimetype */
static const gchar *
extension_for(
	const gchar *mimetype
){
	if (g_strcmp0(mimetype, "image/png") == 0)
		return "png";
	if (g_strcmp0(mimetype, "image/jpeg") == 0)
		return "jpg";
	if (g_strcmp0(mimetype, "image/gif") == 0)
		return "gif";
	return "webp";
}

/*
 * copy_image:
 *
 * Reads @source (size-capped), probes the bytes actually read (no
 * time-of-check/time-of-use gap) and writes them to @dest, 0600.
 */
static gboolean
copy_image(
	const gchar  *source,
	const gchar  *dest,
	gint64        max_bytes,
	gchar       **mimetype,
	gint         *width,
	gint         *height,
	gint64       *size,
	GError      **error
){
	g_autofree gchar *data = NULL;
	g_autoptr(GError) local = NULL;
	gsize len;

	if (!lattice_sticker_probe_image(source, max_bytes, NULL, NULL, NULL, NULL, error))
		return FALSE;
	if (!g_file_get_contents(source, &data, &len, &local) || (gint64)len > max_bytes)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot read %s", source);
		return FALSE;
	}
	if (!lattice_sticker_probe_image_data((const guint8 *)data, len, mimetype, width, height, error))
		return FALSE;
	if (!g_file_set_contents_full(dest, data, (gssize)len, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s", local->message);
		return FALSE;
	}
	*size = (gint64)len;
	return TRUE;
}

/*
 * build_output:
 *
 * The validated @source pack written into @out_dir: each image under the
 * name `<shortcode>.<ext>`, the avatar as `avatar.<ext>`, and a generated
 * pack.yaml.
 */
static gboolean
build_output(
	LatticeStickerPack  *source,
	const gchar         *id,
	const gchar         *out_dir,
	gint64               max_bytes,
	GError             **error
){
	g_autoptr(LatticeStickerPack) out = NULL;
	g_autofree gchar *yaml = NULL;
	g_autofree gchar *manifest = NULL;
	g_autoptr(GError) local = NULL;
	GListModel *stickers;
	guint i;

	out = lattice_sticker_pack_new(id, lattice_sticker_pack_get_display_name(source), error);
	if (out == NULL)
		return FALSE;
	lattice_sticker_pack_set_usage(out, lattice_sticker_pack_get_usage(source));

	stickers = lattice_sticker_pack_get_stickers(source);
	for (i = 0; i < g_list_model_get_n_items(stickers); i++)
	{
		g_autoptr(LatticeSticker) from = g_list_model_get_item(stickers, i);
		g_autoptr(LatticeSticker) to = NULL;
		g_autofree gchar *mimetype = NULL;
		g_autofree gchar *file = NULL;
		g_autofree gchar *dest = NULL;
		gint width;
		gint height;
		gint64 size;

		if (lattice_sticker_get_path(from) == NULL)
			continue;
		file = g_strdup_printf("%s.%s", lattice_sticker_get_shortcode(from),
		                       extension_for(lattice_sticker_get_mimetype(from)));
		dest = g_build_filename(out_dir, file, NULL);
		if (!copy_image(lattice_sticker_get_path(from), dest, max_bytes, &mimetype, &width, &height, &size, error))
			return FALSE;
		to = lattice_sticker_new(lattice_sticker_get_shortcode(from), error);
		if (to == NULL)
			return FALSE;
		lattice_sticker_set_path(to, dest);
		lattice_sticker_set_body(to, lattice_sticker_get_body(from));
		lattice_sticker_set_usage(to, lattice_sticker_get_usage(from));
		lattice_sticker_set_info(to, mimetype, width, height, size);
		if (!lattice_sticker_pack_add_sticker(out, to, error))
			return FALSE;
	}
	if (g_list_model_get_n_items(lattice_sticker_pack_get_stickers(out)) == 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the pack has no acceptable images");
		return FALSE;
	}

	yaml = lattice_sticker_pack_to_yaml(out);
	manifest = g_build_filename(out_dir, LATTICE_STICKER_PACK_MANIFEST, NULL);
	if (!g_file_set_contents_full(manifest, yaml, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s", local->message);
		return FALSE;
	}
	return TRUE;
}

#ifdef LATTICE_HAVE_ARCHIVE

/*
 * safe_entry_name:
 *
 * The base name an archive entry is extracted under, or NULL to refuse
 * the archive: absolute paths, `..` and backslashes are attacks, not
 * names.  Hidden files and macOS resource forks are skipped (""), the
 * rest flattened to their base name.
 */
static gchar *
safe_entry_name(
	const gchar *path
){
	g_auto(GStrv) parts = NULL;
	guint n;
	guint i;

	if (path == NULL || *path == '\0' || path[0] == '/' || strchr(path, '\\') != NULL)
		return NULL;
	parts = g_strsplit(path, "/", -1);
	n = g_strv_length(parts);
	for (i = 0; i < n; i++)
	{
		if (strcmp(parts[i], "..") == 0)
			return NULL;
		if (parts[i][0] == '.' || strcmp(parts[i], "__MACOSX") == 0)
			return g_strdup("");
	}
	while (n > 0 && *parts[n - 1] == '\0')
		n--;
	if (n == 0)
		return g_strdup("");
	return g_strdup(parts[n - 1]);
}

/*
 * extract_zip:
 *
 * Unpacks @zip into @dest (flat), refusing anything but regular files
 * and enforcing the per-entry, entry-count and total caps.
 */
static gboolean
extract_zip(
	const gchar  *zip,
	const gchar  *dest,
	gint64        max_bytes,
	GError      **error
){
	g_autoptr(GHashTable) names = NULL;
	struct archive *a;
	struct archive_entry *entry;
	gint64 total;
	guint count;
	gboolean ok;
	gint status;

	a = archive_read_new();
	archive_read_support_format_zip(a);
	if (archive_read_open_filename(a, zip, 16384) != ARCHIVE_OK)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", zip, archive_error_string(a));
		archive_read_free(a);
		return FALSE;
	}
	names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	status = ARCHIVE_OK;
	total = 0;
	count = 0;
	ok = TRUE;
	while (ok && (status = archive_read_next_header(a, &entry)) == ARCHIVE_OK)
	{
		g_autofree gchar *name = NULL;
		g_autofree gchar *target = NULL;
		g_autoptr(GByteArray) data = NULL;
		g_autoptr(GError) local = NULL;
		gint64 cap;
		guint8 buffer[16384];
		la_ssize_t got;

		if (++count > LATTICE_STICKER_PACK_MAX_IMAGES + 2)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s has too many entries", zip);
			ok = FALSE;
			break;
		}
		if (archive_entry_filetype(entry) == AE_IFDIR)
			continue;
		name = safe_entry_name(archive_entry_pathname(entry));
		if (name == NULL || archive_entry_filetype(entry) != AE_IFREG)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
			            "%s: refusing an entry that is not a plain relative file", zip);
			ok = FALSE;
			break;
		}
		if (*name == '\0')
			continue;
		if (g_hash_table_contains(names, name))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: two entries named %s", zip, name);
			ok = FALSE;
			break;
		}
		g_hash_table_add(names, g_strdup(name));

		/* read at most cap + 1 bytes: one more than allowed proves too big */
		cap = strcmp(name, LATTICE_STICKER_PACK_MANIFEST) == 0 ? 64 * 1024 : max_bytes;
		data = g_byte_array_new();
		while ((got = archive_read_data(a, buffer, sizeof buffer)) > 0)
		{
			g_byte_array_append(data, buffer, (guint)got);
			if ((gint64)data->len > cap || total + (gint64)data->len > IMPORT_TOTAL_MAX_BYTES)
				break;
		}
		if (got < 0)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", zip, archive_error_string(a));
			ok = FALSE;
			break;
		}
		if ((gint64)data->len > cap || total + (gint64)data->len > IMPORT_TOTAL_MAX_BYTES)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: %s is too large", zip, name);
			ok = FALSE;
			break;
		}
		total += data->len;
		target = g_build_filename(dest, name, NULL);
		if (!g_file_set_contents_full(target, (const gchar *)data->data, (gssize)data->len,
		                              G_FILE_SET_CONTENTS_CONSISTENT, 0600, &local))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s", local->message);
			ok = FALSE;
		}
	}
	if (ok && status != ARCHIVE_EOF)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", zip, archive_error_string(a));
		ok = FALSE;
	}
	archive_read_free(a);
	return ok;
}

#endif /* LATTICE_HAVE_ARCHIVE */

/**
 * lattice_sticker_store_import:
 * @self: a #LatticeStickerStore
 * @source: a pack directory, or a `.zip` (when
 *   lattice_sticker_store_can_import_zip())
 * @pack_id: (nullable): the id of the new pack; %NULL derives it from
 *   @source's name
 * @error: return location for a #GError
 *
 * Imports a pack into the user pack directory and adds it to the store.
 * Every image is re-validated (magic bytes, `stickers.max_size_kb`,
 * dimensions, inside the source) and copied under a name lattice chooses,
 * with a generated `pack.yaml`; invalid images are skipped.  Fails with
 * %LATTICE_ERROR_CONFLICT when the pack id exists, %LATTICE_ERROR_NOT_SUPPORTED
 * for a .zip without libarchive, %LATTICE_ERROR_DENIED for a .zip entry
 * escaping its directory, and %LATTICE_ERROR_FAILED when no image is
 * acceptable.  Nothing is left behind on failure.
 *
 * Returns: (transfer none) (nullable): the imported pack
 */
LatticeStickerPack *
lattice_sticker_store_import(
	LatticeStickerStore  *self,
	const gchar          *source,
	const gchar          *pack_id,
	GError              **error
){
	g_autoptr(LatticeStickerPack) from = NULL;
	g_autoptr(LatticeStickerPack) imported = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *id = NULL;
	g_autofree gchar *user_dir = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *staging = NULL;
	g_autofree gchar *out_dir = NULL;
	gboolean is_zip;
	gint64 max_bytes;

	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);
	g_return_val_if_fail(source != NULL, NULL);

	is_zip = g_file_test(source, G_FILE_TEST_IS_REGULAR) && g_str_has_suffix(source, ".zip");
	if (!is_zip && !g_file_test(source, G_FILE_TEST_IS_DIR))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s is neither a directory nor a .zip", source);
		return NULL;
	}
	if (is_zip && !lattice_sticker_store_can_import_zip())
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "this build of lattice cannot read .zip packs (ARCHIVE=0); unpack it and import the directory");
		return NULL;
	}

	/* the id, and where the pack will live */
	if (pack_id != NULL)
		id = g_strdup(pack_id);
	else
	{
		id = g_path_get_basename(source);
		if (is_zip)
			id[strlen(id) - strlen(".zip")] = '\0';
	}
	if (!lattice_sticker_pack_validate_id(id, error))
		return NULL;
	user_dir = lattice_sticker_store_get_user_dir(self);
	target = g_build_filename(user_dir, id, NULL);
	if (g_file_test(target, G_FILE_TEST_EXISTS) || find_pack(self, id) >= 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_CONFLICT, "a pack named \"%s\" already exists", id);
		return NULL;
	}
	if (g_mkdir_with_parents(user_dir, 0700) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", user_dir, g_strerror(saved));
		return NULL;
	}

	/* a private staging directory beside the target, so the final step is a rename */
	staging = g_build_filename(user_dir, ".import-XXXXXX", NULL);
	if (g_mkdtemp_full(staging, 0700) == NULL)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", user_dir, g_strerror(saved));
		return NULL;
	}
	max_bytes = lattice_sticker_store_get_max_image_bytes(self);

#ifdef LATTICE_HAVE_ARCHIVE
	if (is_zip)
	{
		g_autofree gchar *unpacked = g_build_filename(staging, "src", id, NULL);

		if (g_mkdir_with_parents(unpacked, 0700) != 0 || !extract_zip(source, unpacked, max_bytes, error))
		{
			if (error != NULL && *error == NULL)
				g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot unpack %s", source);
			remove_tree(staging);
			return NULL;
		}
		from = lattice_sticker_pack_new_from_dir(unpacked, max_bytes, error);
	}
	else
#endif
		from = lattice_sticker_pack_load_dir(source, id, max_bytes, error);
	if (from == NULL)
	{
		remove_tree(staging);
		return NULL;
	}

	/* the validated copy, then the rename into place */
	out_dir = g_build_filename(staging, "out", NULL);
	if (g_mkdir(out_dir, 0700) != 0 || !build_output(from, id, out_dir, max_bytes, error))
	{
		if (error != NULL && *error == NULL)
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "cannot write %s", out_dir);
		remove_tree(staging);
		return NULL;
	}
	if (g_rename(out_dir, target) != 0)
	{
		gint saved = errno;

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s: %s", target, g_strerror(saved));
		remove_tree(staging);
		return NULL;
	}
	remove_tree(staging);

	imported = lattice_sticker_pack_new_from_dir(target, max_bytes, &local);
	if (imported == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "imported pack cannot be read: %s", local->message);
		return NULL;
	}
	g_list_store_append(self->packs, imported);
	return imported;
}

/* ── search ──────────────────────────────────────────────────────────── */

/**
 * lattice_sticker_store_search:
 * @self: a #LatticeStickerStore
 * @query: what the user typed, with or without colons (`:bl`, `bl`);
 *   empty lists everything
 * @usage: only images usable this way (%LATTICE_STICKER_USAGE_NONE: any)
 * @limit: the most results (0 means 50; capped at 500)
 *
 * Shortcode completion: case-insensitive, prefix matches first (in pack
 * order), then substring matches.  Loads local packs first if needed.
 *
 * Returns: (transfer full): a #GListModel of #LatticeSticker
 */
GListModel *
lattice_sticker_store_search(
	LatticeStickerStore *self,
	const gchar         *query,
	LatticeStickerUsage  usage,
	guint                limit
){
	g_return_val_if_fail(LATTICE_IS_STICKER_STORE(self), NULL);

	if (!self->loaded)
		lattice_sticker_store_load(self);
	return lattice_sticker_packs_search(G_LIST_MODEL(self->packs), query, usage, limit);
}

/* The emoticon each name stands for: the first with an mxc:// image, as
 * find_emoticon() has it, or else the first.  The packs own what is in it. */
static GHashTable *
emoticons_by_name(
	GListModel *packs
){
	GHashTable *named = g_hash_table_new(g_str_hash, g_str_equal);
	guint p;
	guint i;

	for (p = 0; p < g_list_model_get_n_items(packs); p++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, p);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);

		for (i = 0; i < g_list_model_get_n_items(stickers); i++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);
			const gchar *name = lattice_sticker_get_shortcode(sticker);
			LatticeSticker *had = g_hash_table_lookup(named, name);

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0)
				continue;
			if (had == NULL || (lattice_sticker_get_url(had) == NULL && lattice_sticker_get_url(sticker) != NULL))
				g_hash_table_replace(named, (gpointer)name, sticker);
		}
	}
	return named;
}

/**
 * lattice_sticker_packs_search:
 * @packs: a #GListModel of #LatticeStickerPack (local, account or room
 *   packs, in the order they are offered)
 * @query: what the user typed, with or without colons; empty lists
 *   everything
 * @usage: only images usable this way (%LATTICE_STICKER_USAGE_NONE: any)
 * @limit: the most results (0 means 50; capped at 500)
 *
 * The search of lattice_sticker_store_search() over any list of packs:
 * case-insensitive, prefix matches first (in pack order), then
 * substring matches.
 *
 * With %LATTICE_STICKER_USAGE_EMOTICON every name is there once: the emoji
 * `:name:` stands for in a message
 * (lattice_sticker_packs_find_emoticon()), not those of later packs that
 * are called the same.  Stickers are sent as they are, so all are listed.
 *
 * Returns: (transfer full): a #GListModel of #LatticeSticker
 */
GListModel *
lattice_sticker_packs_search(
	GListModel          *packs,
	const gchar         *query,
	LatticeStickerUsage  usage,
	guint                limit
){
	g_autoptr(GHashTable) named = NULL;
	g_autofree gchar *needle = NULL;
	GListStore *results;
	guint pass;
	guint found;
	guint n_packs;

	g_return_val_if_fail(G_IS_LIST_MODEL(packs), NULL);

	if (limit == 0)
		limit = 50;
	limit = MIN(limit, 500);
	needle = g_ascii_strdown(query != NULL ? query : "", -1);
	g_strstrip(needle);
	g_strdelimit(needle, ":", ' ');
	g_strstrip(needle);

	results = g_list_store_new(LATTICE_TYPE_STICKER);
	found = 0;
	n_packs = g_list_model_get_n_items(packs);
	if (usage == LATTICE_STICKER_USAGE_EMOTICON)
		named = emoticons_by_name(packs);
	/* pass 0: prefix matches; pass 1: substring matches that are not prefixes */
	for (pass = 0; pass < 2 && found < limit; pass++)
	{
		guint p;

		for (p = 0; p < n_packs && found < limit; p++)
		{
			g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, p);
			GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
			guint i;

			for (i = 0; i < g_list_model_get_n_items(stickers) && found < limit; i++)
			{
				g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, i);
				g_autofree gchar *code = g_ascii_strdown(lattice_sticker_get_shortcode(sticker), -1);
				const gchar *hit;

				if (usage != LATTICE_STICKER_USAGE_NONE &&
				    (lattice_sticker_pack_get_sticker_usage(pack, sticker) & usage) == 0)
					continue;
				hit = strstr(code, needle);
				if (hit == NULL || (pass == 0 && hit != code) || (pass == 1 && hit == code))
					continue;
				/* taken out as it is listed: a pack may be there twice */
				if (named != NULL)
				{
					if (g_hash_table_lookup(named, lattice_sticker_get_shortcode(sticker)) != sticker)
						continue;
					g_hash_table_remove(named, lattice_sticker_get_shortcode(sticker));
				}
				g_list_store_append(results, sticker);
				found++;
			}
		}
	}
	return G_LIST_MODEL(results);
}

/* ── custom emoji in outgoing messages ───────────────────────────────── */

/* The emoticon @code names in @packs (first pack wins), with an mxc:// image. */
static LatticeSticker *
find_emoticon(
	GListModel  *packs,
	const gchar *code
){
	guint n;
	guint i;

	n = g_list_model_get_n_items(packs);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		LatticeSticker *sticker;

		sticker = lattice_sticker_pack_lookup(pack, code);
		if (sticker != NULL && lattice_sticker_get_url(sticker) != NULL &&
		    (lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) != 0)
			return sticker;
	}
	return NULL;
}

/**
 * lattice_sticker_packs_find_emoticon:
 * @packs: a #GListModel of #LatticeStickerPack
 * @shortcode: a shortcode, without colons
 *
 * The custom emoji a message or a reaction can name: usable as one, with an
 * `mxc://` image.  The first pack that has it wins.
 *
 * Returns: (transfer full) (nullable): it, or %NULL
 */
LatticeSticker *
lattice_sticker_packs_find_emoticon(
	GListModel  *packs,
	const gchar *shortcode
){
	LatticeSticker *sticker;

	g_return_val_if_fail(G_IS_LIST_MODEL(packs), NULL);
	sticker = find_emoticon(packs, shortcode);
	return sticker != NULL ? g_object_ref(sticker) : NULL;
}

/**
 * lattice_sticker_packs_find_image:
 * @packs: a #GListModel of #LatticeStickerPack
 * @url: an `mxc://` URI
 *
 * Returns: (transfer full) (nullable): the first sticker or emoji whose
 *   image is @url, or %NULL
 */
LatticeSticker *
lattice_sticker_packs_find_image(
	GListModel  *packs,
	const gchar *url
){
	guint i;
	guint k;

	g_return_val_if_fail(G_IS_LIST_MODEL(packs), NULL);
	for (i = 0; url != NULL && i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);

		for (k = 0; k < g_list_model_get_n_items(stickers); k++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);

			if (g_strcmp0(lattice_sticker_get_url(sticker), url) == 0)
				return g_steal_pointer(&sticker);
		}
	}
	return NULL;
}

/* A shortcode as it may appear in escaped HTML text: no markup characters. */
static gboolean
emoticon_code_char(
	gchar c
){
	return c != '\0' && c != ':' && c != '<' && c != '>' && c != '&' && c != '"' && c != '\'' &&
	       !g_ascii_isspace(c);
}

/* Past the code span that the backticks at @p open, or past them when
 * nothing closes them (then they are text). */
static const gchar *
skip_code(
	const gchar *p
){
	gsize ticks = strspn(p, "`");
	const gchar *q = p + ticks;

	while ((q = strchr(q, '`')) != NULL)
	{
		gsize n = strspn(q, "`");

		q += n;
		if (n == ticks)
			return q;
	}
	return p + ticks;
}

/**
 * lattice_sticker_packs_next_emoticon:
 * @packs: a #GListModel of #LatticeStickerPack
 * @text: composer text (UTF-8, Markdown)
 * @from: byte offset to start at: 0, or where the last one ended
 * @start: (out): byte offset of the first colon
 * @end: (out): byte offset just past the last colon
 *
 * The next `:shortcode:` in @text that
 * lattice_sticker_packs_render_emoticons() will send as a picture, so that
 * a composer can show it as one.  Code between backticks is passed over.
 *
 * Returns: (transfer full) (nullable): the custom emoji, or %NULL when
 *   there is none (@start and @end are not set then)
 *
 * Since: 0.74.0
 */
LatticeSticker *
lattice_sticker_packs_next_emoticon(
	GListModel  *packs,
	const gchar *text,
	gsize        from,
	gsize       *start,
	gsize       *end
){
	const gchar *p;

	g_return_val_if_fail(G_IS_LIST_MODEL(packs), NULL);
	g_return_val_if_fail(start != NULL && end != NULL, NULL);

	if (text == NULL || from >= strlen(text) || g_list_model_get_n_items(packs) == 0)
		return NULL;
	p = text + from;
	while (*p != '\0')
	{
		const gchar *q = p + 1;

		if (*p == '`')
		{
			p = skip_code(p);
			continue;
		}
		while (*p == ':' && emoticon_code_char(*q) && (gsize)(q - p) <= 100)
			q++;
		if (*p == ':' && *q == ':' && q > p + 1)
		{
			g_autofree gchar *code = g_strndup(p + 1, (gsize)(q - p - 1));
			LatticeSticker *sticker = find_emoticon(packs, code);

			if (sticker != NULL)
			{
				*start = (gsize)(p - text);
				*end = (gsize)(q + 1 - text);
				return g_object_ref(sticker);
			}
		}
		p++;
	}
	return NULL;
}

/**
 * lattice_sticker_packs_render_emoticons:
 * @packs: a #GListModel of #LatticeStickerPack
 * @body: the plain body about to be sent
 * @formatted: (nullable): its HTML (Markdown output), or %NULL for plain text
 *
 * Turns every `:shortcode:` that names a custom emoji of @packs (an image
 * with an `mxc://` URL and emoticon usage) into
 * `<img data-mx-emoticon src="mxc://..." alt=":shortcode:"
 * title=":shortcode:" height="32">` (MSC2545).  Text inside `<code>`
 * and `<pre>` and inside tags is left alone.  The plain @body keeps the
 * `:shortcode:` text, which is what clients without custom emoji show.
 *
 * Returns: (transfer full) (nullable): the new formatted body, or %NULL
 *   when no custom emoji was used (send @formatted unchanged)
 */
gchar *
lattice_sticker_packs_render_emoticons(
	GListModel  *packs,
	const gchar *body,
	const gchar *formatted
){
	g_autofree gchar *base = NULL;
	GString *out;
	const gchar *p;
	guint code_depth;
	gboolean changed;

	g_return_val_if_fail(G_IS_LIST_MODEL(packs), NULL);
	if (body == NULL || strchr(body, ':') == NULL || g_list_model_get_n_items(packs) == 0)
		return NULL;

	/* plain text becomes HTML first: escaped, newlines as <br> */
	if (formatted != NULL)
		base = g_strdup(formatted);
	else
	{
		g_autofree gchar *escaped = g_markup_escape_text(body, -1);
		gchar **lines = g_strsplit(escaped, "\n", -1);

		base = g_strjoinv("<br>", lines);
		g_strfreev(lines);
	}

	out = g_string_sized_new(strlen(base) + 64);
	code_depth = 0;
	changed = FALSE;
	p = base;
	while (*p != '\0')
	{
		if (*p == '<')
		{
			const gchar *end = strchr(p, '>');
			gsize len = (end != NULL) ? (gsize)(end - p + 1) : strlen(p);

			/* track <code>/<pre>: emoji inside them stay text */
			if (g_ascii_strncasecmp(p, "<code", 5) == 0 || g_ascii_strncasecmp(p, "<pre", 4) == 0)
				code_depth++;
			else if ((g_ascii_strncasecmp(p, "</code", 6) == 0 || g_ascii_strncasecmp(p, "</pre", 5) == 0) &&
			         code_depth > 0)
				code_depth--;
			g_string_append_len(out, p, (gssize)len);
			p += len;
			continue;
		}
		if (*p == ':' && code_depth == 0)
		{
			const gchar *q = p + 1;

			while (emoticon_code_char(*q) && (gsize)(q - p) <= 100)
				q++;
			if (*q == ':' && q > p + 1)
			{
				g_autofree gchar *code = g_strndup(p + 1, (gsize)(q - p - 1));
				LatticeSticker *sticker = find_emoticon(packs, code);

				if (sticker != NULL)
				{
					g_autofree gchar *src = g_markup_escape_text(lattice_sticker_get_url(sticker), -1);
					g_autofree gchar *alt = g_markup_escape_text(code, -1);

					g_string_append_printf(out, "<img data-mx-emoticon src=\"%s\" alt=\":%s:\" "
					                       "title=\":%s:\" height=\"32\">", src, alt, alt);
					changed = TRUE;
					p = q + 1;
					continue;
				}
			}
		}
		g_string_append_c(out, *p);
		p++;
	}
	if (!changed)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}
