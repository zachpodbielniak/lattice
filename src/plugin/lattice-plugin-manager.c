/* lattice-plugin-manager.c - discovery, grants, hooks and commands
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The plugin manager is owned by LatticeApp (lattice_app_get_plugins()).
 * It:
 *
 * - discovers plugin directories in $LATTICE_PLUGINS_DIR (a ':' list),
 *   plugins.dirs, ~/.config/lattice/plugins, ~/.local/share/lattice/plugins,
 *   /etc/lattice/plugins, $(DATADIR)/lattice/plugins and
 *   /usr/share/lattice/plugins, in that order; the first plugin with a
 *   given id wins (so a copy higher up overrides one below it), later
 *   ones are reported shadowed;
 * - honours plugins.enabled (none loaded) and plugins.disabled;
 * - grants capabilities from plugins.grants ("id:capability"), and only
 *   those the manifest also requested: deny by default;
 * - loads each plugin in its own runtime (one sandbox per plugin);
 * - dispatches typed hooks and runs /commands;
 * - isolates failures: a plugin whose call crashes, loops past its budget
 *   or overruns its memory is unloaded and marked FAILED with the reason,
 *   and every other plugin keeps running.  Host-API refusals
 *   (LATTICE_ERROR_DENIED, invalid arguments) fail the call only.
 *
 * Outbound effects (::send-message, ::notification) are queued while a plugin
 * runs and emitted after its call returns, so a handler can never re-enter
 * a plugin's VM mid-call.  Hook dispatch is not re-entrant either: a
 * dispatch from inside a signal handler of a running dispatch is refused.
 *
 * Logs name plugins, hooks and the kind of failure, never message content.
 */

#include "lattice.h"
#include "util/lattice-file-private.h"
#include "plugin/lattice-plugin-private.h"
#include "plugin/lattice-media-picker-private.h"
#include "matrix-glib.h"

#include <stdlib.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <glib/gstdio.h>
#include <libsoup/soup.h>

/* a registered /command */
typedef struct
{
	LatticePlugin *plugin;      /* borrowed: plugins live in self->plugins */
	gchar         *description;
} CommandEntry;

static void
command_entry_free(
	gpointer data
){
	CommandEntry *entry = data;

	g_free(entry->description);
	g_free(entry);
}

/* an effect queued while a plugin runs */
typedef enum
{
	EFFECT_SEND,
	EFFECT_NOTIFY,
	EFFECT_SHOW,
	EFFECT_WIDGET,     /* a widget's data (a: instance id, b: JSON) */
	EFFECT_PICKER      /* a media picker opened (object) */
} EffectKind;

typedef struct
{
	EffectKind  kind;
	gchar      *plugin_id;
	gchar      *a;           /* room id or title */
	gchar      *b;           /* text or body */
	GObject    *object;      /* EFFECT_PICKER: the picker (ref) */
} PendingEffect;

static void
pending_effect_free(
	gpointer data
){
	PendingEffect *effect = data;

	g_free(effect->plugin_id);
	g_free(effect->a);
	g_free(effect->b);
	g_clear_object(&effect->object);
	g_free(effect);
}

/* ── the storage thread (data) ───────────────────────────────────────── */

/*
 * StorageWriter:
 *
 * Writes plugin storage files off the main loop.  The main loop puts the
 * new text of a file in @pending (the latest text per file wins) and, when
 * the file was not already waiting, queues its path; the thread takes the
 * text and writes it atomically.  @io is held from taking the text until
 * the file is on disk, so a reader (lattice_plugin_manager_storage_read_
 * internal(), on a load worker) sees either the queued text or the written
 * file, never the file before a write it should see.  The main loop only
 * ever takes @lock, and only around table updates.
 */
typedef struct
{
	gatomicrefcount  ref;
	GMutex           lock;     /* pending, thread, quitting */
	GMutex           io;       /* held while a file is being written */
	GHashTable      *pending;  /* path -> StorageText */
	GAsyncQueue     *queue;    /* StorageJob */
	GThread         *thread;   /* started at the first write */
	gboolean         quitting;
	GWeakRef         owner;    /* the LatticePluginManager */
	GHashTable      *serials;  /* path -> how many changes this process made to it */
} StorageWriter;

typedef struct
{
	gchar      *text;      /* the whole store as this process has it */
	gsize       len;
	GHashTable *changes;   /* key -> value or NULL (deleted), since the last write */
	gboolean    failed;    /* its write failed: it waits, with no job queued for it */
} StorageText;

typedef enum
{
	STORAGE_JOB_READ,      /* another process wrote the file */
	STORAGE_JOB_WRITE,
	STORAGE_JOB_BARRIER,
	STORAGE_JOB_QUIT
} StorageJobKind;

static void storage_give(LatticePluginManager *self, const gchar *path, JsonObject *store);
static void storage_writer_unref(gpointer data);

/* a synchronous flush: the caller waits on @cond until @done */
typedef struct
{
	GMutex   mutex;
	GCond    cond;
	gboolean done;
} StorageBarrier;

typedef struct
{
	StorageJobKind  kind;
	gchar          *path;    /* WRITE */
	GTask          *task;    /* BARRIER, asynchronous */
	StorageBarrier *barrier; /* BARRIER, synchronous */
} StorageJob;

static gboolean storage_push(StorageWriter *writer, StorageJob *job);

static void
storage_text_free(
	gpointer data
){
	StorageText *text = data;

	g_free(text->text);
	g_clear_pointer(&text->changes, g_hash_table_unref);
	g_free(text);
}

static StorageWriter *
storage_writer_new(void)
{
	StorageWriter *writer;

	writer = g_new0(StorageWriter, 1);
	g_atomic_ref_count_init(&writer->ref);
	g_mutex_init(&writer->lock);
	g_mutex_init(&writer->io);
	writer->pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, storage_text_free);
	writer->queue = g_async_queue_new();
	g_weak_ref_init(&writer->owner, NULL);
	writer->serials = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	return writer;
}

static StorageWriter *
storage_writer_ref(
	StorageWriter *writer
){
	g_atomic_ref_count_inc(&writer->ref);
	return writer;
}

static void
storage_writer_unref(
	gpointer data
){
	StorageWriter *writer = data;

	if (!g_atomic_ref_count_dec(&writer->ref))
		return;
	g_hash_table_unref(writer->pending);
	g_async_queue_unref(writer->queue);
	g_weak_ref_clear(&writer->owner);
	g_hash_table_unref(writer->serials);
	g_mutex_clear(&writer->lock);
	g_mutex_clear(&writer->io);
	g_free(writer);
}

/* The object in @text, or NULL. */
static JsonObject *
storage_parse(
	const gchar *text,
	gsize        len
){
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonNode *root;

	if (text == NULL || !json_parser_load_from_data(parser, text, (gssize)len, NULL))
		return NULL;
	root = json_parser_get_root(parser);
	return root != NULL && JSON_NODE_HOLDS_OBJECT(root) ? json_object_ref(json_node_get_object(root)) : NULL;
}

/* @changes on top of @store. */
static void
storage_overlay(
	JsonObject *store,
	GHashTable *changes
){
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_hash_table_iter_init(&it, changes);
	while (g_hash_table_iter_next(&it, &key, &value))
	{
		if (value != NULL)
			json_object_set_string_member(store, key, value);
		else if (json_object_has_member(store, key))
			json_object_remove_member(store, key);
	}
}

/* What a plugin's store holds now that another process wrote it, too. */
typedef struct
{
	StorageWriter *writer;   /* ref */
	gchar         *path;
	JsonObject    *store;
	guint          serial;   /* the path's, when the file was read */
} StorageNews;

/* Main loop: the plugin whose file it is goes on with the new store, and
 * with what it changed itself and is not written yet. */
static gboolean
storage_take_news(
	gpointer data
){
	StorageNews *news = data;
	g_autoptr(LatticePluginManager) self = g_weak_ref_get(&news->writer->owner);

	if (self != NULL)
	{
		gboolean current;

		/* changed here since the file was read: what was read would undo
		 * that, so it is read again behind the change */
		g_mutex_lock(&news->writer->lock);
		current = GPOINTER_TO_UINT(g_hash_table_lookup(news->writer->serials, news->path)) == news->serial;
		if (!current)
		{
			StorageJob *job = g_new0(StorageJob, 1);

			job->kind = STORAGE_JOB_READ;
			job->path = g_strdup(news->path);
			storage_push(news->writer, job);
		}
		g_mutex_unlock(&news->writer->lock);
		if (current)
			storage_give(self, news->path, news->store);
	}
	json_object_unref(news->store);
	storage_writer_unref(news->writer);
	g_free(news->path);
	g_free(news);
	return G_SOURCE_REMOVE;
}

/* Tells the main loop of @store (taken). */
static void
storage_tell(
	StorageWriter *writer,
	const gchar   *path,
	JsonObject    *store,
	guint          serial
){
	StorageNews *news = g_new0(StorageNews, 1);

	news->writer = storage_writer_ref(writer);
	news->path = g_strdup(path);
	news->store = store;
	news->serial = serial;
	g_idle_add_full(G_PRIORITY_DEFAULT, storage_take_news, news, NULL);
}

/* Holds the file against the other lattice processes (the daemon and its
 * clients); -1 when it cannot, which only loses that. */
static gint
storage_lock_file(
	const gchar *path
){
	g_autofree gchar *name = g_strconcat(path, ".lock", NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);
	gint fd;

	g_mkdir_with_parents(dir, 0700);
	fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd >= 0 && flock(fd, LOCK_EX) != 0)
	{
		close(fd);
		return -1;
	}
	return fd;
}

/*
 * storage_keep_failed:
 *
 * Puts @text (taken), whose write failed, back to wait for the next write
 * of @path or the next flush.  When something changed meanwhile, that
 * newer text already holds the whole store: only the keys it has to write
 * are added to, a newer change of a key winning over the one that failed.
 */
static void
storage_keep_failed(
	StorageWriter *writer,
	const gchar   *path,
	StorageText   *text
){
	StorageText *newer;
	GHashTableIter it;
	gpointer key;
	gpointer value;

	g_mutex_lock(&writer->lock);
	newer = g_hash_table_lookup(writer->pending, path);
	if (newer == NULL)
	{
		text->failed = TRUE;
		g_hash_table_insert(writer->pending, g_strdup(path), text);
		g_mutex_unlock(&writer->lock);
		return;
	}
	g_hash_table_iter_init(&it, text->changes);
	while (g_hash_table_iter_next(&it, &key, &value))
		if (!g_hash_table_contains(newer->changes, key))
			g_hash_table_insert(newer->changes, g_strdup(key), g_strdup(value));
	g_mutex_unlock(&writer->lock);
	storage_text_free(text);
}

/*
 * storage_retry_failed:
 *
 * Queues a write of every file whose last one failed (before a flush).
 * Called with writer->lock held.
 */
static void
storage_retry_failed(
	StorageWriter *writer
){
	GHashTableIter it;
	gpointer path;
	gpointer value;

	g_hash_table_iter_init(&it, writer->pending);
	while (g_hash_table_iter_next(&it, &path, &value))
	{
		StorageText *text = value;
		StorageJob *job;

		if (!text->failed)
			continue;
		job = g_new0(StorageJob, 1);
		job->kind = STORAGE_JOB_WRITE;
		job->path = g_strdup(path);
		if (storage_push(writer, job))
			text->failed = FALSE;
	}
}

/*
 * storage_write_one:
 *
 * The storage thread's part of one WRITE: take the latest text of @path
 * (none when an earlier job already wrote it) and write it.  Another
 * lattice process may have written the file since this one read it, so
 * what changed here goes on top of what is in it.  A failure is logged
 * with the file and the reason; the plugin's store in memory keeps the
 * change, and the next write or flush tries again
 * (storage_keep_failed()).
 */
static void
storage_write_one(
	StorageWriter *writer,
	const gchar   *path
){
	StorageText *text = NULL;
	gpointer key = NULL;
	g_autoptr(GError) error = NULL;
	gboolean written = FALSE;
	guint serial;

	g_mutex_lock(&writer->io);
	g_mutex_lock(&writer->lock);
	if (g_hash_table_steal_extended(writer->pending, path, &key, (gpointer *)&text))
		g_free(key);
	serial = GPOINTER_TO_UINT(g_hash_table_lookup(writer->serials, path));
	g_mutex_unlock(&writer->lock);
	if (text != NULL)
	{
		gint lock = storage_lock_file(path);
		g_autofree gchar *disk = NULL;
		g_autofree gchar *merged = NULL;
		g_autoptr(JsonObject) store = NULL;
		gsize len = 0;

		if (g_file_test(path, G_FILE_TEST_IS_REGULAR) && !g_file_test(path, G_FILE_TEST_IS_SYMLINK))
			g_file_get_contents(path, &disk, &len, NULL);
		store = len <= LATTICE_PLUGIN_STORAGE_MAX_BYTES ? storage_parse(disk, len) : NULL;
		if (store != NULL)
		{
			g_autoptr(JsonNode) root = json_node_new(JSON_NODE_OBJECT);

			storage_overlay(store, text->changes);
			json_node_set_object(root, store);
			merged = json_to_string(root, FALSE);
		}
		if (merged != NULL && strlen(merged) > LATTICE_PLUGIN_STORAGE_MAX_BYTES)
			g_warning("plugin storage %s was not written: it would exceed its cap", path);
		else if (!lattice_file_write_atomic(path, merged != NULL ? merged : text->text,
		                                    merged != NULL ? (gssize)strlen(merged) : (gssize)text->len, 0600, &error))
			g_warning("plugin storage %s was not written: %s", path, error->message);
		else
			written = TRUE;
		if (written && merged != NULL)
		{
			g_autoptr(JsonObject) ours = storage_parse(text->text, text->len);
			g_autoptr(JsonNode) a = json_node_new(JSON_NODE_OBJECT);
			g_autoptr(JsonNode) b = json_node_new(JSON_NODE_OBJECT);

			json_node_set_object(a, ours);
			json_node_set_object(b, store);
			if (!json_node_equal(a, b))
				storage_tell(writer, path, json_object_ref(store), serial);
		}
		if (lock >= 0)
			close(lock);
		if (written)
			storage_text_free(text);
		else
			storage_keep_failed(writer, path, text);
	}
	g_mutex_unlock(&writer->io);
}

/* The storage thread's part of one READ. */
static void
storage_read_one(
	StorageWriter *writer,
	const gchar   *path
){
	g_autofree gchar *text = NULL;
	JsonObject *store;
	gsize len = 0;
	gboolean pending;
	guint serial;

	g_mutex_lock(&writer->lock);
	/* a change waits to be written: that write reads the file as well */
	pending = g_hash_table_contains(writer->pending, path);
	serial = GPOINTER_TO_UINT(g_hash_table_lookup(writer->serials, path));
	g_mutex_unlock(&writer->lock);
	if (pending || !g_file_test(path, G_FILE_TEST_IS_REGULAR) || g_file_test(path, G_FILE_TEST_IS_SYMLINK) ||
	    !g_file_get_contents(path, &text, &len, NULL) || len > LATTICE_PLUGIN_STORAGE_MAX_BYTES)
		return;
	store = storage_parse(text, len);
	if (store != NULL)
		storage_tell(writer, path, store, serial);
}

/*
 * storage_thread:
 *
 * Runs the jobs in the order they were queued, so a flush completes only
 * after every write queued before it.  Ends at QUIT, after the jobs ahead.
 */
static gpointer
storage_thread(
	gpointer data
){
	StorageWriter *writer = data;
	gboolean running = TRUE;

	while (running)
	{
		StorageJob *job = g_async_queue_pop(writer->queue);

		switch (job->kind)
		{
		case STORAGE_JOB_READ:
			storage_read_one(writer, job->path);
			break;
		case STORAGE_JOB_WRITE:
			storage_write_one(writer, job->path);
			break;
		case STORAGE_JOB_BARRIER:
			if (job->task != NULL)
				g_task_return_boolean(job->task, TRUE);
			if (job->barrier != NULL)
			{
				g_mutex_lock(&job->barrier->mutex);
				job->barrier->done = TRUE;
				g_cond_signal(&job->barrier->cond);
				g_mutex_unlock(&job->barrier->mutex);
			}
			break;
		case STORAGE_JOB_QUIT:
			running = FALSE;
			break;
		}
		g_free(job->path);
		g_clear_object(&job->task);
		g_free(job);
	}
	storage_writer_unref(writer);
	return NULL;
}

/*
 * storage_push:
 *
 * Queues @job, starting the thread first if needed.  Called with
 * writer->lock held.  FALSE (and @job freed) once the writer is quitting.
 */
static gboolean
storage_push(
	StorageWriter *writer,
	StorageJob    *job
){
	if (writer->quitting)
	{
		g_free(job->path);
		g_clear_object(&job->task);
		g_free(job);
		return FALSE;
	}
	if (writer->thread == NULL)
		writer->thread = g_thread_new("lattice-plugin-storage", storage_thread, storage_writer_ref(writer));
	g_async_queue_push(writer->queue, job);
	return TRUE;
}

/**
 * LatticePluginManager:
 *
 * Discovers, loads and runs plugins, and isolates their failures.
 */
struct _LatticePluginManager
{
	GObject         parent_instance;

	LatticeConfig  *config;
	GListStore     *plugins;      /* LatticePlugin, discovery order */
	GHashTable     *commands;     /* name -> CommandEntry */
	GPtrArray      *warnings;
	GStrv           search_path;  /* NULL: the default */
	GPtrArray      *pending;      /* PendingEffect, while a call runs */
	gboolean        loaded;
	guint           depth;        /* plugin calls in progress */
	GHashTable     *timers;       /* "plugin\ntimer" -> PluginTimer */
	GHashTable     *requests;     /* request id -> PluginRequest (network) */
	SoupSession    *http;         /* plugins' network capability, lazy */
	gchar          *http_proxy;   /* the matrix.proxy @http was made with */
	guint           next_request;
	GHashTable     *pickers;      /* picker id -> LatticeMediaPicker (open ones) */
	guint           next_picker;
	StorageWriter  *storage;      /* plugin storage files, written off the main loop */
	GFileMonitor   *storage_monitor; /* the other processes' writes, or NULL */
	guint           generation;   /* bumped by every (un)load: stale async loads stop */

	/* secret settings (credentials): where they are kept, and the ones
	 * read already ("owner:key@origin" -> the value, wiped when dropped) */
	LatticePluginSecretStoreFunc secret_store;
	gpointer        secret_store_data;
	GHashTable     *secrets;
};

G_DEFINE_FINAL_TYPE(LatticePluginManager, lattice_plugin_manager, G_TYPE_OBJECT)

enum
{
	SIGNAL_SEND_MESSAGE,
	SIGNAL_NOTIFY,
	SIGNAL_PLUGIN_FAILED,
	SIGNAL_LOADED,
	SIGNAL_SHOW,
	SIGNAL_WIDGET_UPDATE,
	SIGNAL_MEDIA_PICKER,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* a credential's memory: wiped before it is freed */
static void
secret_free(
	gpointer data
){
	gchar *secret = data;

	if (secret != NULL)
		explicit_bzero(secret, strlen(secret));
	g_free(secret);
}

/* The secret store's name of @plugin's secret @key for @origin: the
 * owner (the suite, or the plugin), the key and the site it is for.  A
 * token saved for one server is never sent to another. */
static gchar *
secret_name(
	LatticePlugin *plugin,
	const gchar   *key,
	const gchar   *origin
){
	g_autofree gchar *owner = lattice_plugin_get_secret_owner_internal(plugin, key);

	return owner != NULL && origin != NULL ? g_strdup_printf("%s:%s@%s", owner, key, origin) : NULL;
}

/* the account name lattice's plugin secrets are kept under */
#define SECRET_ACCOUNT "lattice-plugins"

static MatrixSecretStore *
secret_store(
	LatticePluginManager *self
){
	GObject *store = self->secret_store != NULL ? self->secret_store(self->secret_store_data) : NULL;

	return store != NULL && MATRIX_IS_SECRET_STORE(store) ? MATRIX_SECRET_STORE(store) : NULL;
}


/* ── timers and network requests (data) ──────────────────────────────── */

typedef struct
{
	LatticePluginManager *manager;   /* weak: removes its timers before it goes */
	gchar                *plugin;
	gchar                *name;
	guint                 source;
	gboolean              repeat;
} PluginTimer;

static void
plugin_timer_free(
	gpointer data
){
	PluginTimer *t = data;

	if (t->source != 0)
		g_source_remove(t->source);
	g_free(t->plugin);
	g_free(t->name);
	g_free(t);
}

typedef struct
{
	LatticePluginManager *manager;   /* weak */
	gchar                *plugin;
	gchar                *id;
	gchar                *url;
	gboolean              file;      /* a lattice.file_*() call, not a request */
	guint                 number;    /* the order they were asked for in */
	struct _Fetch        *waiting;   /* owned: not sent yet, too many are on their way */
	GCancellable         *cancellable;
} PluginRequest;

static void fetch_free(struct _Fetch *f);

static void
plugin_request_free(
	gpointer data
){
	PluginRequest *r = data;

	g_cancellable_cancel(r->cancellable);
	g_object_unref(r->cancellable);
	g_clear_pointer(&r->waiting, fetch_free);
	g_free(r->plugin);
	g_free(r->id);
	g_free(r->url);
	g_free(r);
}

/* Timers and requests of @plugin (NULL: every plugin's) are dropped. */
static void close_pickers(LatticePluginManager *self, const gchar *plugin_id);

static void
forget_plugin_work(
	LatticePluginManager *self,
	LatticePlugin        *plugin
){
	GHashTableIter iter;
	gpointer value;

	/* its media pickers close with it */
	close_pickers(self, plugin != NULL ? lattice_plugin_get_id(plugin) : NULL);
	g_hash_table_iter_init(&iter, self->timers);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (plugin == NULL || g_strcmp0(((PluginTimer *)value)->plugin, lattice_plugin_get_id(plugin)) == 0)
			g_hash_table_iter_remove(&iter);
	g_hash_table_iter_init(&iter, self->requests);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (plugin == NULL || g_strcmp0(((PluginRequest *)value)->plugin, lattice_plugin_get_id(plugin)) == 0)
			g_hash_table_iter_remove(&iter);
}

static void
lattice_plugin_manager_dispose(
	GObject *object
){
	LatticePluginManager *self;

	self = LATTICE_PLUGIN_MANAGER(object);
	if (self->storage_monitor != NULL)
		g_signal_handlers_disconnect_by_data(self->storage_monitor, self);
	g_clear_object(&self->storage_monitor);
	lattice_plugin_manager_unload_all(self);
	if (self->http != NULL)
		soup_session_abort(self->http);
	g_clear_object(&self->http);
	g_clear_pointer(&self->http_proxy, g_free);
	g_clear_object(&self->plugins);
	g_clear_object(&self->config);

	/* the storage thread finishes the writes it holds, then ends; nobody
	 * waits for it here (a host that must know they are on disk flushes
	 * first: lattice_plugin_manager_flush_storage_async()) */
	if (self->storage != NULL)
	{
		StorageJob *job = g_new0(StorageJob, 1);
		GThread *thread;

		job->kind = STORAGE_JOB_QUIT;
		g_mutex_lock(&self->storage->lock);
		if (self->storage->thread != NULL)
			storage_push(self->storage, job);
		else
			g_free(job);
		self->storage->quitting = TRUE;
		thread = g_steal_pointer(&self->storage->thread);
		g_mutex_unlock(&self->storage->lock);
		if (thread != NULL)
			g_thread_unref(thread);
	}
	G_OBJECT_CLASS(lattice_plugin_manager_parent_class)->dispose(object);
}

static void
lattice_plugin_manager_finalize(
	GObject *object
){
	LatticePluginManager *self;

	self = LATTICE_PLUGIN_MANAGER(object);
	g_hash_table_unref(self->commands);
	g_hash_table_unref(self->timers);
	g_hash_table_unref(self->requests);
	g_hash_table_unref(self->pickers);
	g_hash_table_unref(self->secrets);
	g_ptr_array_unref(self->warnings);
	g_ptr_array_unref(self->pending);
	g_strfreev(self->search_path);
	g_clear_pointer(&self->storage, storage_writer_unref);
	G_OBJECT_CLASS(lattice_plugin_manager_parent_class)->finalize(object);
}

static void
lattice_plugin_manager_class_init(
	LatticePluginManagerClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_plugin_manager_dispose;
	object_class->finalize = lattice_plugin_manager_finalize;

	/**
	 * LatticePluginManager::send-message:
	 * @self: the manager
	 * @plugin_id: the plugin sending
	 * @room_id: the target room
	 * @text: the message body (plain text)
	 *
	 * A plugin holding `send_messages` asked to send a message as the
	 * user.  The sync layer connects here; nothing is sent otherwise.
	 * Emitted after the plugin's call returned.
	 */
	signals[SIGNAL_SEND_MESSAGE] = g_signal_new("send-message", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                            0, NULL, NULL, NULL, G_TYPE_NONE, 3,
	                                            G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticePluginManager::notification:
	 * @self: the manager
	 * @plugin_id: the plugin notifying
	 * @title: the title, one line of plain text
	 * @body: the body, plain text without control characters
	 *
	 * A plugin holding `notify` asked for a notification.  Emitted after
	 * the plugin's call returned.
	 */
	signals[SIGNAL_NOTIFY] = g_signal_new("notification", G_TYPE_FROM_CLASS(klass),
	                                      G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                      G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticePluginManager::plugin-failed:
	 * @self: the manager
	 * @plugin: the plugin, now %LATTICE_PLUGIN_STATE_FAILED
	 *
	 * A loaded plugin crashed, ran past its budget or overran its memory
	 * and was unloaded; lattice_plugin_get_state_reason() says why.
	 */
	signals[SIGNAL_PLUGIN_FAILED] = g_signal_new("plugin-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                             0, NULL, NULL, NULL, G_TYPE_NONE, 1, LATTICE_TYPE_PLUGIN);
	/**
	 * LatticePluginManager::loaded:
	 * @self: the manager
	 *
	 * A load finished (lattice_plugin_manager_load_all() or its
	 * asynchronous form): the plugin list, states and warnings are
	 * current.  A frontend showing plugins refreshes here.
	 */
	signals[SIGNAL_LOADED] = g_signal_new("loaded", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                      0, NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticePluginManager::show:
	 * @self: the manager
	 * @plugin_id: the plugin
	 * @title: what it is (one line)
	 * @text: the text: several lines, plain (control characters other
	 *   than line breaks and tabs removed)
	 *
	 * A plugin answers a command with more than a line (a list, a
	 * report): the frontend shows @text to read and select, until it is
	 * closed (lattice.show()).
	 */
	signals[SIGNAL_SHOW] = g_signal_new("show", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
	                                    G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticePluginManager::widget-update:
	 * @self: the manager
	 * @plugin_id: the plugin
	 * @instance_id: the placed widget the data is for
	 * @json: the widget's data as JSON, not checked yet (the widget
	 *   provider reads it with lattice_widget_data_new_from_json())
	 *
	 * A plugin holding `widgets` sent a widget's data later
	 * (lattice.widget_update(), after an http_response).  Emitted after
	 * the plugin's call returned.
	 */
	signals[SIGNAL_WIDGET_UPDATE] = g_signal_new("widget-update", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                             0, NULL, NULL, NULL, G_TYPE_NONE, 3,
	                                             G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
	/**
	 * LatticePluginManager::media-picker:
	 * @self: the manager
	 * @picker: the picker a plugin's command opened
	 *
	 * A plugin holding `media` opened a picker from one of its /commands
	 * (lattice.media_picker_open()); the app hands it to the frontends
	 * (LatticeApp::plugin-media-picker).  Emitted after the plugin's call
	 * returned; the plugin fills the picker as its answers arrive.
	 */
	signals[SIGNAL_MEDIA_PICKER] = g_signal_new("media-picker", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                            NULL, NULL, NULL, G_TYPE_NONE, 1, LATTICE_TYPE_MEDIA_PICKER);
}

static void
lattice_plugin_manager_init(
	LatticePluginManager *self
){
	self->plugins = g_list_store_new(LATTICE_TYPE_PLUGIN);
	self->commands = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, command_entry_free);
	self->warnings = g_ptr_array_new_with_free_func(g_free);
	self->pending = g_ptr_array_new_with_free_func(pending_effect_free);
	self->timers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, plugin_timer_free);
	self->requests = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, plugin_request_free);
	self->pickers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->secrets = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, secret_free);
	self->storage = storage_writer_new();
	g_weak_ref_set(&self->storage->owner, self);
}

/**
 * lattice_plugin_manager_new:
 * @config: (nullable): the configuration (`plugins.*`); %NULL for defaults
 *
 * A manager with nothing loaded; call lattice_plugin_manager_load_all().
 *
 * Returns: (transfer full): a new #LatticePluginManager
 */
LatticePluginManager *
lattice_plugin_manager_new(
	LatticeConfig *config
){
	LatticePluginManager *self;

	self = g_object_new(LATTICE_TYPE_PLUGIN_MANAGER, NULL);
	self->config = config != NULL ? g_object_ref(config) : lattice_config_new();
	return self;
}

/**
 * lattice_plugin_manager_get_config:
 * @self: a #LatticePluginManager
 *
 * Returns: (transfer none): the configuration
 */
LatticeConfig *
lattice_plugin_manager_get_config(
	LatticePluginManager *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	return self->config;
}

/**
 * lattice_plugin_manager_set_search_path:
 * @self: a #LatticePluginManager
 * @dirs: (nullable) (array zero-terminated=1): directories to search, in
 *   order, or %NULL for the default
 *
 * Replaces the plugin search path (tests, portable installs).  The
 * default is `plugins.dirs`, `$XDG_DATA_HOME/lattice/plugins`, then the
 * system directory.  Takes effect at the next load.
 */
void
lattice_plugin_manager_set_search_path(
	LatticePluginManager *self,
	const gchar * const  *dirs
){
	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	g_strfreev(self->search_path);
	self->search_path = dirs != NULL ? g_strdupv((gchar **)dirs) : NULL;
}

/* @dir (taken) onto the path, once */
static void
add_dir(
	GStrvBuilder *builder,
	GPtrArray    *seen,
	gchar        *dir
){
	guint i;

	for (i = 0; i < seen->len; i++)
		if (strcmp(g_ptr_array_index(seen, i), dir) == 0)
		{
			g_free(dir);
			return;
		}
	g_strv_builder_add(builder, dir);
	g_ptr_array_add(seen, dir);
}

/*
 * lattice_plugin_data_dir_internal:
 * @name: (nullable): a file or folder in it
 *
 * The data directory lattice was installed with, or @name in it.  An
 * Android app has no $(DATADIR): what the APK carries is unpacked into the
 * app's own files, the first of the system data directories there.
 *
 * Returns: (transfer full): the path
 */
gchar *
lattice_plugin_data_dir_internal(
	const gchar *name
){
	return lattice_file_installed_dir_internal(name);
}

/**
 * lattice_plugin_manager_get_search_path:
 * @self: a #LatticePluginManager
 *
 * The directories searched for plugins, highest first (a plugin found
 * higher up shadows one with the same id below it): each folder of
 * $LATTICE_PLUGINS_DIR (separated by ':'), plugins.dirs,
 * $XDG_CONFIG_HOME/lattice/plugins (your own, dropped in by hand),
 * $XDG_DATA_HOME/lattice/plugins (`make install-plugins`),
 * /etc/lattice/plugins, $(DATADIR)/lattice/plugins (`make install`; on
 * Android the folder the app's own files were unpacked into) and
 * /usr/share/lattice/plugins (`sudo make install-plugins`, packages);
 * each folder once.  lattice_plugin_manager_set_search_path() replaces it.
 *
 * Returns: (transfer full) (array zero-terminated=1): the directories
 *   searched for plugins, in order (`~` expanded)
 */
gchar **
lattice_plugin_manager_get_search_path(
	LatticePluginManager *self
){
	g_auto(GStrv) configured = NULL;
	GStrvBuilder *builder;
	GPtrArray *seen;
	const gchar *env;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	if (self->search_path != NULL)
		return g_strdupv(self->search_path);

	builder = g_strv_builder_new();
	seen = g_ptr_array_new_with_free_func(g_free);
	/* $LATTICE_PLUGINS_DIR first: a plugin there overrides every other */
	env = g_getenv("LATTICE_PLUGINS_DIR");
	if (env != NULL && *env != '\0')
	{
		g_auto(GStrv) dirs = g_strsplit(env, G_SEARCHPATH_SEPARATOR_S, -1);

		for (i = 0; dirs[i] != NULL; i++)
			if (*dirs[i] != '\0')
				add_dir(builder, seen, lattice_path_expand(dirs[i]));
	}
	configured = lattice_config_get_string_list(self->config, "plugins.dirs");
	for (i = 0; configured != NULL && configured[i] != NULL; i++)
	{
		if (*configured[i] != '\0')
			add_dir(builder, seen, lattice_path_expand(configured[i]));
	}
	add_dir(builder, seen, g_build_filename(g_get_user_config_dir(), "lattice", "plugins", NULL));
	add_dir(builder, seen, g_build_filename(g_get_user_data_dir(), "lattice", "plugins", NULL));
#ifndef G_OS_WIN32
	add_dir(builder, seen, g_strdup("/etc/lattice/plugins"));
	add_dir(builder, seen, g_build_filename(LATTICE_SYSCONFDIR, "lattice", "plugins", NULL));
#endif
	/* where `make install` put them ($(DATADIR), /usr/local/share by
	 * default), then the distribution's */
	add_dir(builder, seen, lattice_plugin_data_dir_internal("plugins"));
#ifndef G_OS_WIN32
	add_dir(builder, seen, g_strdup("/usr/share/lattice/plugins"));
#endif
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	g_ptr_array_unref(seen);
	return result;
}

static void
add_warning(
	LatticePluginManager *self,
	const gchar          *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
add_warning(
	LatticePluginManager *self,
	const gchar          *format,
	...
){
	va_list args;
	gchar *text;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_ptr_array_add(self->warnings, text);
}

/* ── effects ─────────────────────────────────────────────────────────── */

static void
flush_effects(
	LatticePluginManager *self
){
	g_autoptr(GPtrArray) effects = NULL;
	guint i;

	if (self->depth > 0 || self->pending->len == 0)
		return;
	effects = g_steal_pointer(&self->pending);
	self->pending = g_ptr_array_new_with_free_func(pending_effect_free);
	for (i = 0; i < effects->len; i++)
	{
		PendingEffect *e = g_ptr_array_index(effects, i);

		if (e->kind == EFFECT_PICKER)
		{
			/* the plugin may have closed it (opened another) meanwhile */
			if (!lattice_media_picker_get_closed(LATTICE_MEDIA_PICKER(e->object)))
				g_signal_emit(self, signals[SIGNAL_MEDIA_PICKER], 0, e->object);
		}
		else if (e->kind == EFFECT_WIDGET)
			g_signal_emit(self, signals[SIGNAL_WIDGET_UPDATE], 0, e->plugin_id, e->a, e->b);
		else if (e->kind == EFFECT_NOTIFY)
			g_signal_emit(self, signals[SIGNAL_NOTIFY], 0, e->plugin_id, e->a, e->b);
		else if (e->kind == EFFECT_SHOW)
			g_signal_emit(self, signals[SIGNAL_SHOW], 0, e->plugin_id, e->a, e->b);
		else
			g_signal_emit(self, signals[SIGNAL_SEND_MESSAGE], 0, e->plugin_id, e->a, e->b);
	}
}

/*
 * count_effect:
 *
 * An effect of @bytes that waits for the end of @plugin's call, against
 * what one call may queue: the copies are lattice's memory, not the
 * plugin's, so its own memory limit does not count them.  FALSE with
 * LATTICE_ERROR_DENIED past it, as for messages.
 */
static gboolean
count_effect(
	LatticePlugin  *plugin,
	const gchar    *function,
	gsize           bytes,
	GError        **error
){
	if (lattice_plugin_count_effect(plugin, bytes))
		return TRUE;
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
	            "lattice.%s: one call shows, notifies and updates at most %d times and %d bytes", function,
	            LATTICE_PLUGIN_MAX_EFFECTS_PER_CALL, LATTICE_PLUGIN_MAX_EFFECT_BYTES_PER_CALL);
	return FALSE;
}

static void
queue_effect(
	LatticePluginManager *self,
	EffectKind            kind,
	LatticePlugin        *plugin,
	const gchar          *a,
	const gchar          *b
){
	PendingEffect *effect;

	effect = g_new0(PendingEffect, 1);
	effect->kind = kind;
	effect->plugin_id = g_strdup(lattice_plugin_get_id(plugin));
	effect->a = g_strdup(a);
	effect->b = g_strdup(b);
	g_ptr_array_add(self->pending, effect);
	flush_effects(self);
}

gboolean
lattice_plugin_manager_emit_widget_update_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *instance_id,
	const gchar           *json,
	GError               **error
){
	if (!count_effect(plugin, "widget_update", strlen(instance_id) + strlen(json), error))
		return FALSE;
	queue_effect(self, EFFECT_WIDGET, plugin, instance_id, json);
	return TRUE;
}

void
lattice_plugin_manager_emit_send_message(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *room_id,
	const gchar          *text
){
	queue_effect(self, EFFECT_SEND, plugin, room_id, text);
}

gboolean
lattice_plugin_manager_emit_notify(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	const gchar           *body,
	GError               **error
){
	if (!count_effect(plugin, "notify", strlen(title) + strlen(body), error))
		return FALSE;
	queue_effect(self, EFFECT_NOTIFY, plugin, title, body);
	return TRUE;
}

gboolean
lattice_plugin_manager_emit_show(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	const gchar           *text,
	GError               **error
){
	if (!count_effect(plugin, "show", strlen(title) + strlen(text), error))
		return FALSE;
	queue_effect(self, EFFECT_SHOW, plugin, title, text);
	return TRUE;
}

/* ── commands ────────────────────────────────────────────────────────── */

gboolean
lattice_plugin_manager_add_command(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *name,
	const gchar           *description,
	GError               **error
){
	CommandEntry *entry;

	entry = g_hash_table_lookup(self->commands, name);
	if (entry != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "/%s is already registered by %s", name,
		            lattice_plugin_get_id(entry->plugin));
		return FALSE;
	}
	if (lattice_plugin_get_n_commands(plugin) >= LATTICE_PLUGIN_MAX_COMMANDS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice.register_command: at most %d commands",
		            LATTICE_PLUGIN_MAX_COMMANDS);
		return FALSE;
	}
	entry = g_new0(CommandEntry, 1);
	entry->plugin = plugin;
	entry->description = g_strdup(description);
	g_hash_table_insert(self->commands, g_strdup(name), entry);
	lattice_plugin_add_command(plugin, name);
	return TRUE;
}

static gboolean
command_owned_by(
	gpointer key,
	gpointer value,
	gpointer user_data
){
	(void)key;
	return ((CommandEntry *)value)->plugin == user_data;
}

static void
remove_commands_of(
	LatticePluginManager *self,
	LatticePlugin        *plugin
){
	g_hash_table_foreach_remove(self->commands, command_owned_by, plugin);
	lattice_plugin_clear_commands(plugin);
}

/* ── failure isolation ───────────────────────────────────────────────── */

/*
 * fail_plugin:
 *
 * Unloads a plugin whose call crashed or overran a limit and records why.
 * The log line names the plugin and hook only: the reason can quote the
 * plugin's own data, which may be message content.
 */
static void
fail_plugin(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *what,
	const gchar          *reason
){
	LatticePluginRuntime *runtime;

	close_pickers(self, lattice_plugin_get_id(plugin));
	runtime = lattice_plugin_get_runtime_object(plugin);
	if (runtime != NULL)
		lattice_plugin_runtime_unload(runtime);
	lattice_plugin_set_runtime_object(plugin, NULL);
	remove_commands_of(self, plugin);
	forget_plugin_work(self, plugin);
	lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_FAILED, reason);
	g_message("plugin %s failed in %s and was disabled for this session", lattice_plugin_get_id(plugin), what);
	g_signal_emit(self, signals[SIGNAL_PLUGIN_FAILED], 0, plugin);
}

/*
 * call_plugin:
 *
 * One hook call with its context set up, its veto collected and its
 * failure handled: LATTICE_ERROR_PLUGIN disables the plugin; any other
 * error (a host refusal) fails the call only.
 */
static gboolean
call_plugin(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	LatticePluginHook      hook,
	GVariant              *payload,
	GVariant             **result,
	gboolean              *vetoed,
	gchar                **veto_reason,
	GError               **error
){
	g_autoptr(GError) local = NULL;
	g_autoptr(GVariant) out = NULL;
	g_autofree gchar *reason = NULL;
	LatticePluginRuntime *runtime;
	gboolean ok;

	runtime = lattice_plugin_get_runtime_object(plugin);
	if (runtime == NULL || lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_PLUGIN, "plugin %s is not loaded",
		            lattice_plugin_get_id(plugin));
		return FALSE;
	}

	g_object_ref(plugin);
	g_object_ref(runtime);
	self->depth++;
	lattice_plugin_begin_call(plugin, (gint)hook, FALSE);
	ok = lattice_plugin_runtime_call_hook(runtime, hook, payload, &out, &local);
	if (lattice_plugin_take_veto(plugin, &reason) && vetoed != NULL)
	{
		*vetoed = TRUE;
		if (veto_reason != NULL)
			*veto_reason = g_steal_pointer(&reason);
	}
	lattice_plugin_end_call(plugin);
	self->depth--;
	g_object_unref(runtime);

	if (!ok)
	{
		if (g_error_matches(local, LATTICE_ERROR, LATTICE_ERROR_PLUGIN))
			fail_plugin(self, plugin, lattice_plugin_hook_get_function(hook), local->message);
		else
			g_info("plugin %s: %s refused a host call", lattice_plugin_get_id(plugin),
			       lattice_plugin_hook_get_function(hook));
		g_propagate_error(error, g_steal_pointer(&local));
	}
	else if (result != NULL)
		*result = g_steal_pointer(&out);
	g_object_unref(plugin);
	flush_effects(self);
	return ok;
}

/* ── loading ─────────────────────────────────────────────────────────── */

/*
 * grant_capability:
 *
 * The capability of one grant ("network" of "network@0123456789abcdef"),
 * or NULL when the fingerprint is malformed.
 */
static gchar *
grant_capability(
	const gchar *grant
){
	const gchar *at = strchr(grant, '@');
	guint i;

	if (at == NULL)
		return g_strdup(grant);
	if (strlen(at + 1) != 16)
		return NULL;
	for (i = 1; i <= 16; i++)
		if (!g_ascii_isxdigit(at[i]))
			return NULL;
	return g_strndup(grant, at - grant);
}

/*
 * grant_text:
 *
 * What plugins.grants holds for @plugin's @capability: the capability,
 * and for a scoped one (files, network) the fingerprint of what the
 * manifest says it reaches.
 */
static gchar *
grant_text(
	LatticePlugin *plugin,
	const gchar   *capability
){
	g_autofree gchar *digest = plugin != NULL ? lattice_plugin_get_capability_digest(plugin, capability) : NULL;

	return digest != NULL ? g_strdup_printf("%s@%s", capability, digest) : g_strdup(capability);
}

/*
 * parse_grants:
 *
 * plugins.grants as id -> GPtrArray of capabilities; malformed entries
 * and unknown capabilities are warnings and grant nothing.
 */
static GHashTable *
parse_grants(
	LatticePluginManager *self
){
	g_auto(GStrv) entries = NULL;
	GHashTable *grants;
	guint i;

	grants = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	entries = lattice_config_get_string_list(self->config, "plugins.grants");
	for (i = 0; entries != NULL && entries[i] != NULL; i++)
	{
		g_auto(GStrv) parts = g_strsplit(entries[i], ":", 2);
		g_autofree gchar *cap = NULL;
		GPtrArray *caps;

		if (g_strv_length(parts) == 2)
			cap = grant_capability(parts[1]);
		if (cap == NULL || !lattice_plugin_validate_id(parts[0], NULL) || !lattice_plugin_capability_is_known(cap))
		{
			add_warning(self, "plugins.grants: ignoring \"%s\" (expected plugin-id:capability)", entries[i]);
			continue;
		}
		caps = g_hash_table_lookup(grants, parts[0]);
		if (caps == NULL)
		{
			caps = g_ptr_array_new_with_free_func(g_free);
			g_hash_table_insert(grants, g_strdup(parts[0]), caps);
		}
		g_ptr_array_add(caps, g_strdup(parts[1]));
	}
	return grants;
}

/*
 * apply_grants:
 *
 * What the plugin gets: each requested capability that is also granted.
 * A grant for something the manifest did not request is a warning.
 */
static void
apply_grants(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	GHashTable           *grants
){
	g_auto(GStrv) requested = NULL;
	GPtrArray *given;
	GStrvBuilder *builder;
	GStrv granted;
	guint i;

	requested = lattice_plugin_get_requested_capabilities(plugin);
	given = g_hash_table_lookup(grants, lattice_plugin_get_id(plugin));
	builder = g_strv_builder_new();
	for (i = 0; given != NULL && i < given->len; i++)
	{
		const gchar *grant = g_ptr_array_index(given, i);
		g_autofree gchar *cap = grant_capability(grant);
		g_autofree gchar *want = NULL;

		if (!g_strv_contains((const gchar * const *)requested, cap))
		{
			add_warning(self, "plugins.grants: %s does not request \"%s\"; not granted",
			            lattice_plugin_get_id(plugin), cap);
			continue;
		}
		/* a scoped grant holds only for what the user saw: the files or
		 * origins it reaches now must be the ones approved */
		want = grant_text(plugin, cap);
		if (strcmp(grant, want) != 0)
		{
			add_warning(self, "plugins.grants: %s now asks for different %s access; not granted until approved again",
			            lattice_plugin_get_id(plugin), cap);
			continue;
		}
		g_strv_builder_add(builder, cap);
	}
	granted = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	lattice_plugin_set_granted(plugin, (const gchar * const *)granted);
	g_strfreev(granted);
}

/* ── plugin storage files ────────────────────────────────────────────── */

/* Main loop: @store is what @path holds now. */
static void
storage_give(
	LatticePluginManager *self,
	const gchar          *path,
	JsonObject           *store
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->plugins)); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);
		g_autofree gchar *own = lattice_plugin_host_storage_path(plugin);

		if (strcmp(own, path) == 0 && lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_LOADED)
			lattice_plugin_set_storage_internal(plugin, store, NULL);
	}
}

static void
storage_reread(
	LatticePluginManager *self,
	const gchar          *path
){
	StorageJob *job = g_new0(StorageJob, 1);

	job->kind = STORAGE_JOB_READ;
	job->path = g_strdup(path);
	g_mutex_lock(&self->storage->lock);
	storage_push(self->storage, job);
	g_mutex_unlock(&self->storage->lock);
}

/* The directory itself has appeared: GIO looks for a missing one every few
 * seconds only, and says nothing of the files that were in it by then. */
static void
storage_reread_all(
	LatticePluginManager *self,
	const gchar          *dir
){
	guint i;

	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->plugins)); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);
		g_autofree gchar *own = lattice_plugin_host_storage_path(plugin);
		g_autofree gchar *parent = g_path_get_dirname(own);

		if (strcmp(parent, dir) == 0 && lattice_plugin_get_state(plugin) == LATTICE_PLUGIN_STATE_LOADED)
			storage_reread(self, own);
	}
}

static void
on_storage_dir(
	GFileMonitor      *monitor,
	GFile             *file,
	GFile             *other,
	GFileMonitorEvent  event,
	gpointer           user_data
){
	LatticePluginManager *self = user_data;
	g_autofree gchar *path = g_file_get_path(event == G_FILE_MONITOR_EVENT_RENAMED && other != NULL ? other : file);

	(void)monitor;
	if (path != NULL && event == G_FILE_MONITOR_EVENT_CREATED)
		storage_reread_all(self, path);
	if (path == NULL || !g_str_has_suffix(path, ".json") ||
	    (event != G_FILE_MONITOR_EVENT_CHANGES_DONE_HINT && event != G_FILE_MONITOR_EVENT_RENAMED &&
	     event != G_FILE_MONITOR_EVENT_CREATED && event != G_FILE_MONITOR_EVENT_MOVED_IN))
		return;
	storage_reread(self, path);
}

/* From now on the writes of the other lattice processes are read. */
static void
storage_follow(
	LatticePluginManager *self,
	const gchar          *path
){
	g_autofree gchar *name = NULL;
	g_autoptr(GFile) dir = NULL;

	if (self->storage_monitor != NULL)
		return;
	name = g_path_get_dirname(path);
	dir = g_file_new_for_path(name);
	self->storage_monitor = g_file_monitor_directory(dir, G_FILE_MONITOR_WATCH_MOVES, NULL, NULL);
	if (self->storage_monitor != NULL)
		g_signal_connect(self->storage_monitor, "changed", G_CALLBACK(on_storage_dir), self);
}

/*
 * lattice_plugin_manager_storage_write_internal:
 *
 * Queues @text (taken) as the new contents of the storage file @path.
 * Main loop; never touches the disk.  A later write of the same file
 * before this one reached the disk replaces it.  @key is what changed, to
 * @value (NULL: deleted).
 */
void
lattice_plugin_manager_storage_write_internal(
	LatticePluginManager *self,
	const gchar          *path,
	gchar                *text,
	gsize                 len,
	const gchar          *key,
	const gchar          *value
){
	StorageText *entry;
	StorageText *earlier;
	gboolean queued;

	storage_follow(self, path);
	entry = g_new0(StorageText, 1);
	entry->text = text;
	entry->len = len;
	g_mutex_lock(&self->storage->lock);
	earlier = g_hash_table_lookup(self->storage->pending, path);
	entry->changes = earlier != NULL ? g_hash_table_ref(earlier->changes)
	                                 : g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	g_hash_table_replace(entry->changes, g_strdup(key), g_strdup(value));
	queued = earlier != NULL && !earlier->failed;
	g_hash_table_replace(self->storage->serials, g_strdup(path), GUINT_TO_POINTER(
		GPOINTER_TO_UINT(g_hash_table_lookup(self->storage->serials, path)) + 1));
	g_hash_table_replace(self->storage->pending, g_strdup(path), entry);
	if (!queued)
	{
		StorageJob *job = g_new0(StorageJob, 1);

		job->kind = STORAGE_JOB_WRITE;
		job->path = g_strdup(path);
		if (!storage_push(self->storage, job))
			g_hash_table_remove(self->storage->pending, path);
	}
	g_mutex_unlock(&self->storage->lock);
}

/*
 * lattice_plugin_manager_storage_read_internal:
 *
 * The contents of the storage file @path: the text still queued for it,
 * else the file (a regular file, not a link).  @text is NULL (and TRUE
 * returned) when there is neither.  Reads the disk: worker threads only.
 */
gboolean
lattice_plugin_manager_storage_read_internal(
	LatticePluginManager  *self,
	const gchar           *path,
	gchar                **text,
	gsize                 *len,
	GError               **error
){
	StorageWriter *writer = self->storage;
	StorageText *queued;
	gboolean ok = TRUE;

	*text = NULL;
	*len = 0;
	g_mutex_lock(&writer->io);
	g_mutex_lock(&writer->lock);
	queued = g_hash_table_lookup(writer->pending, path);
	if (queued != NULL)
	{
		*text = g_memdup2(queued->text, queued->len + 1);
		*len = queued->len;
	}
	g_mutex_unlock(&writer->lock);
	if (queued == NULL && g_file_test(path, G_FILE_TEST_EXISTS))
	{
		if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) || g_file_test(path, G_FILE_TEST_IS_SYMLINK))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s is not a regular file", path);
			ok = FALSE;
		}
		else
			ok = g_file_get_contents(path, text, len, error);
	}
	g_mutex_unlock(&writer->io);
	return ok;
}

/* the synchronous flush's wait */
static void
storage_barrier_wait(
	StorageWriter *writer
){
	StorageBarrier barrier;
	StorageJob *job;
	gboolean queued;

	g_mutex_init(&barrier.mutex);
	g_cond_init(&barrier.cond);
	barrier.done = FALSE;
	job = g_new0(StorageJob, 1);
	job->kind = STORAGE_JOB_BARRIER;
	job->barrier = &barrier;
	g_mutex_lock(&writer->lock);
	storage_retry_failed(writer);
	queued = writer->thread != NULL && storage_push(writer, job);
	if (!queued && writer->thread == NULL)
		g_free(job);
	g_mutex_unlock(&writer->lock);
	if (queued)
	{
		g_mutex_lock(&barrier.mutex);
		while (!barrier.done)
			g_cond_wait(&barrier.cond, &barrier.mutex);
		g_mutex_unlock(&barrier.mutex);
	}
	g_mutex_clear(&barrier.mutex);
	g_cond_clear(&barrier.cond);
}

/**
 * lattice_plugin_manager_flush_storage:
 * @self: a #LatticePluginManager
 *
 * Waits until every plugin storage write queued so far is on disk (one
 * that failed before is tried once more).  This blocks: it is for command-line tools, tests and a host's exit path after
 * its main loop ended, never for a UI thread (use
 * lattice_plugin_manager_flush_storage_async()).
 */
void
lattice_plugin_manager_flush_storage(
	LatticePluginManager *self
){
	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	storage_barrier_wait(self->storage);
}

/**
 * lattice_plugin_manager_flush_storage_async:
 * @self: a #LatticePluginManager
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called once every storage write queued so far
 *   is on disk
 * @user_data: data for @callback
 *
 * The flush without blocking: the storage thread answers once it has
 * written everything queued before this call.
 */
void
lattice_plugin_manager_flush_storage_async(
	LatticePluginManager *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = NULL;
	StorageJob *job;
	gboolean queued;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_plugin_manager_flush_storage_async);
	job = g_new0(StorageJob, 1);
	job->kind = STORAGE_JOB_BARRIER;
	job->task = g_object_ref(task);
	g_mutex_lock(&self->storage->lock);
	storage_retry_failed(self->storage);
	queued = self->storage->thread != NULL && storage_push(self->storage, job);
	if (!queued && self->storage->thread == NULL)
	{
		g_object_unref(job->task);
		g_free(job);
	}
	g_mutex_unlock(&self->storage->lock);
	/* nothing was ever written (or the writer is gone): nothing to wait for */
	if (!queued)
		g_task_return_boolean(task, TRUE);
}

/**
 * lattice_plugin_manager_flush_storage_finish:
 * @self: a #LatticePluginManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once the queued writes are on disk
 */
gboolean
lattice_plugin_manager_flush_storage_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── loading ─────────────────────────────────────────────────────────── */

/*
 * LoadItem:
 * One turned-on plugin on its way in: its runtime (made on the main loop),
 * then, from the worker, its store and its compiled entry or the error.
 */
typedef struct
{
	LatticePlugin        *plugin;
	LatticePluginRuntime *runtime;
	JsonObject           *storage;
	GError               *storage_error;
	GError               *error;
} LoadItem;

static void
load_item_free(
	gpointer data
){
	LoadItem *item = data;

	g_clear_object(&item->plugin);
	g_clear_object(&item->runtime);
	g_clear_pointer(&item->storage, json_object_unref);
	g_clear_error(&item->storage_error);
	g_clear_error(&item->error);
	g_free(item);
}

/*
 * LoadJob:
 * One load_all, in three steps: discover (worker: directories and
 * manifests), plan (main loop: states, grants, runtimes), prepare (worker:
 * storage files, entry scripts read and compiled), then finish (main loop:
 * registration, the list published).  Everything the workers touch is
 * copied into the job first, so they never read the configuration or the
 * manager's lists.
 */
typedef struct
{
	guint      generation;
	GStrv      search_path;
	GPtrArray *found;     /* LatticePlugin, discovery order */
	GPtrArray *warnings;  /* gchar*, from discovery */
	GPtrArray *items;     /* LoadItem, the plugins to load */
} LoadJob;

static void
load_job_free(
	gpointer data
){
	LoadJob *job = data;

	g_strfreev(job->search_path);
	g_ptr_array_unref(job->found);
	g_ptr_array_unref(job->warnings);
	g_ptr_array_unref(job->items);
	g_free(job);
}

/*
 * load_begin:
 *
 * Unloads everything and starts a job, or returns NULL when plugins are
 * off (plugins.enabled FALSE: nothing is listed or loaded).
 */
static LoadJob *
load_begin(
	LatticePluginManager *self
){
	LoadJob *job;

	lattice_plugin_manager_unload_all(self);
	self->generation++;
	if (!lattice_config_get_boolean(self->config, "plugins.enabled"))
		return NULL;
	job = g_new0(LoadJob, 1);
	job->generation = self->generation;
	job->search_path = lattice_plugin_manager_get_search_path(self);
	job->found = g_ptr_array_new_with_free_func(g_object_unref);
	job->warnings = g_ptr_array_new_with_free_func(g_free);
	job->items = g_ptr_array_new_with_free_func(load_item_free);
	return job;
}

/*
 * load_discover:
 *
 * Every valid plugin directory on the search path, first id wins.
 * Subdirectories are visited in name order so the result is stable.
 * Reads directories and manifests: worker thread (or a blocking caller).
 */
static void
load_discover(
	LoadJob *job
){
	g_autoptr(GHashTable) seen = NULL;
	guint i;

	seen = g_hash_table_new(g_str_hash, g_str_equal);
	for (i = 0; job->search_path[i] != NULL; i++)
	{
		g_autoptr(GDir) dir = NULL;
		g_autoptr(GPtrArray) names = NULL;
		const gchar *name;
		guint j;

		dir = g_dir_open(job->search_path[i], 0, NULL);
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
			g_autofree gchar *full = g_build_filename(job->search_path[i], g_ptr_array_index(names, j), NULL);
			g_autoptr(GError) error = NULL;
			LatticePlugin *plugin;

			if (!g_file_test(full, G_FILE_TEST_IS_DIR))
				continue;
			plugin = lattice_plugin_new_from_dir(full, &error);
			if (plugin == NULL)
			{
				g_ptr_array_add(job->warnings, g_strdup(error->message));
				continue;
			}
			if (g_hash_table_contains(seen, lattice_plugin_get_id(plugin)))
			{
				g_ptr_array_add(job->warnings,
				                g_strdup_printf("%s: plugin id \"%s\" is already provided by an earlier directory; skipped",
				                                full, lattice_plugin_get_id(plugin)));
				g_object_unref(plugin);
				continue;
			}
			g_ptr_array_add(job->found, plugin);
			g_hash_table_add(seen, (gpointer)lattice_plugin_get_id(plugin));
		}
	}
}

/*
 * apply_settings:
 *
 * @plugin's values from plugins.settings (`id:key=value`; a shared
 * setting's as `suite:key=value`, the same for every plugin of the
 * suite), each checked against its manifest; one that does not fit is a
 * warning and the default stays.  Before the grants: a site in a setting
 * is part of the network scope the grant was approved for.
 */
static void
apply_settings(
	LatticePluginManager *self,
	LatticePlugin        *plugin
){
	g_auto(GStrv) entries = lattice_config_get_string_list(self->config, "plugins.settings");
	const gchar *id = lattice_plugin_get_id(plugin);
	const gchar *suite = lattice_plugin_get_suite(plugin);
	guint i;

	lattice_plugin_clear_settings_internal(plugin);
	for (i = 0; entries != NULL && entries[i] != NULL; i++)
	{
		const gchar *entry = entries[i];
		const gchar *colon = strchr(entry, ':');
		const gchar *eq;
		g_autofree gchar *owner = NULL;
		g_autofree gchar *key = NULL;
		g_autofree gchar *norm = NULL;
		g_autoptr(GError) error = NULL;
		gboolean mine;

		if (colon == NULL)
			continue;
		owner = g_strndup(entry, (gsize)(colon - entry));
		mine = strcmp(owner, id) == 0;
		if (!mine && g_strcmp0(owner, suite) != 0)
			continue;
		eq = strchr(colon + 1, '=');
		if (eq == NULL)
		{
			add_warning(self, "plugins.settings: ignoring \"%s\" (expected plugin-id:key=value)", entry);
			continue;
		}
		key = g_strndup(colon + 1, (gsize)(eq - colon - 1));
		/* the plugin's own entries for its own settings, the suite's for
		 * the shared ones */
		if (mine == lattice_plugin_get_setting_shared(plugin, key))
			continue;
		if (!lattice_plugin_check_setting(plugin, key, eq + 1, &norm, &error))
		{
			add_warning(self, "plugins.settings: %s: %s; the default is used", id, error->message);
			continue;
		}
		lattice_plugin_set_setting_internal(plugin, key, norm);
	}
}

/**
 * lattice_plugin_manager_set_setting:
 * @self: a #LatticePluginManager
 * @plugin_id: a discovered plugin
 * @key: one of its settings
 * @value: (nullable): the new value; %NULL goes back to the default
 * @error: return location for a #GError
 *
 * Checks @value against the manifest (lattice_plugin_check_setting()),
 * keeps it in `plugins.settings` and on the plugin at once.  A setting
 * that names a site changes the plugin's network scope: the grant then no
 * longer covers it (lattice_plugin_manager_get_unapproved()) until the
 * user approves again.  The caller saves the configuration and reloads
 * the plugins.
 *
 * Returns: %TRUE when the value was kept
 */
gboolean
lattice_plugin_manager_set_setting(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *key,
	const gchar           *value,
	GError               **error
){
	g_auto(GStrv) entries = NULL;
	g_autoptr(GPtrArray) next = NULL;
	g_autofree gchar *prefix = NULL;
	g_autofree gchar *norm = NULL;
	LatticePlugin *plugin;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	plugin = lattice_plugin_manager_lookup(self, plugin_id);
	if (plugin == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no plugin \"%s\"", plugin_id != NULL ? plugin_id : "");
		return FALSE;
	}
	if (value != NULL && !lattice_plugin_check_setting(plugin, key, value, &norm, error))
		return FALSE;
	/* another site: the credentials saved for the old one do not go there */
	if (lattice_plugin_get_setting_is_origin(plugin, key) &&
	    g_strcmp0(norm != NULL && *norm != '\0' ? norm : NULL, lattice_plugin_get_setting(plugin, key)) != 0)
	{
		g_auto(GStrv) secrets = lattice_plugin_get_secrets_for_internal(plugin, key);
		guint k;

		for (k = 0; secrets[k] != NULL; k++)
			if (!lattice_plugin_manager_set_setting(self, plugin_id, secrets[k], NULL, error))
				return FALSE;
	}
	if (value == NULL && !lattice_plugin_has_setting(plugin, key))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s has no setting \"%s\"", plugin_id,
		            key != NULL ? key : "");
		return FALSE;
	}
	/* every other entry kept, this one replaced (or dropped); a shared
	 * setting is kept once, under the suite */
	prefix = g_strdup_printf("%s:%s=", lattice_plugin_get_setting_shared(plugin, key)
	                                   ? lattice_plugin_get_suite(plugin) : plugin_id, key);
	entries = lattice_config_get_string_list(self->config, "plugins.settings");
	next = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; entries != NULL && entries[i] != NULL; i++)
		if (!g_str_has_prefix(entries[i], prefix))
			g_ptr_array_add(next, g_strdup(entries[i]));
	if (norm != NULL)
		g_ptr_array_add(next, g_strconcat(prefix, norm, NULL));
	g_ptr_array_add(next, NULL);
	if (!lattice_config_set_string_list(self->config, "plugins.settings", (const gchar * const *)next->pdata, error))
		return FALSE;
	if (!lattice_plugin_get_setting_shared(plugin, key))
		lattice_plugin_set_setting_internal(plugin, key, norm);
	else
	{
		/* every plugin of the suite has it at once */
		guint n = g_list_model_get_n_items(G_LIST_MODEL(self->plugins));

		for (i = 0; i < n; i++)
		{
			g_autoptr(LatticePlugin) other = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);

			if (g_strcmp0(lattice_plugin_get_suite(other), lattice_plugin_get_suite(plugin)) == 0 &&
			    lattice_plugin_get_setting_shared(other, key))
				lattice_plugin_set_setting_internal(other, key, norm);
		}
	}
	return TRUE;
}

/*
 * lattice_plugin_manager_set_secret_store_func_internal:
 *
 * Where secret settings are kept: @func answers the secret store (a
 * MatrixSecretStore) now, or NULL while it is locked.  The account
 * manager sets it; NULL forgets it.
 */
void
lattice_plugin_manager_set_secret_store_func_internal(
	LatticePluginManager          *self,
	LatticePluginSecretStoreFunc   func,
	gpointer                       user_data
){
	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	self->secret_store = func;
	self->secret_store_data = user_data;
	if (func == NULL)
		g_hash_table_remove_all(self->secrets);
}

typedef struct
{
	gchar *plugin_id;
	gchar *key;
	gchar *name;    /* the secret store's name */
	gchar *value;   /* NULL: forget it */
} SecretJob;

static void
secret_job_free(
	gpointer data
){
	SecretJob *job = data;

	g_free(job->plugin_id);
	g_free(job->key);
	g_free(job->name);
	secret_free(job->value);
	g_free(job);
}

static void
on_secret_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	LatticePluginManager *self = g_task_get_source_object(task);
	SecretJob *job = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	gboolean ok = job->value != NULL ? matrix_secret_store_store_finish(MATRIX_SECRET_STORE(source), result, &error)
	                                 : matrix_secret_store_clear_finish(MATRIX_SECRET_STORE(source), result, &error);

	if (!ok)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "could not keep the secret: %s",
		                        error->message);
		g_object_unref(task);
		return;
	}
	/* the configuration only says whether there is one */
	if (job->value != NULL)
		g_hash_table_replace(self->secrets, g_strdup(job->name), g_strdup(job->value));
	else
		g_hash_table_remove(self->secrets, job->name);
	if (!lattice_plugin_manager_set_setting(self, job->plugin_id, job->key,
	                                        job->value != NULL ? LATTICE_PLUGIN_SECRET_SAVED : NULL, &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/**
 * lattice_plugin_manager_set_secret_async:
 * @self: a #LatticePluginManager
 * @plugin_id: a discovered plugin
 * @key: one of its secret settings
 * @value: (nullable): the credential (an API token); %NULL forgets it
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is kept
 * @user_data: data for @callback
 *
 * Keeps @value in lattice's secret store (the keyring, or the passphrase
 * store), never in the configuration, which only notes that one is
 * saved (LATTICE_PLUGIN_SECRET_SAVED).  It is bound to the site its
 * origin setting holds now: lattice sends it, as the setting's header,
 * on the plugin's requests to that site only, and never to another one
 * that setting is changed to.  The plugin never reads it.  A shared
 * secret is the whole suite's.  The caller saves the configuration.
 */
void
lattice_plugin_manager_set_secret_async(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	const gchar          *key,
	const gchar          *value,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	GTask *task;
	LatticePlugin *plugin;
	MatrixSecretStore *store;
	SecretJob *job;
	g_auto(GStrv) keys = NULL;
	const gchar *origin = NULL;
	const gchar *p;
	guint i;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_plugin_manager_set_secret_async);
	plugin = lattice_plugin_manager_lookup(self, plugin_id);
	if (plugin == NULL || key == NULL || lattice_plugin_get_setting_type(plugin, key) != LATTICE_PLUGIN_SETTING_SECRET)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s has no secret setting \"%s\"",
		                        plugin_id != NULL ? plugin_id : "", key != NULL ? key : "");
		g_object_unref(task);
		return;
	}
	/* the site it goes with: the origin setting it is for, set already */
	keys = lattice_plugin_get_setting_keys(plugin);
	for (i = 0; keys[i] != NULL && origin == NULL; i++)
	{
		g_auto(GStrv) secrets = lattice_plugin_get_secrets_for_internal(plugin, keys[i]);

		if (g_strv_contains((const gchar * const *)secrets, key))
			origin = lattice_plugin_get_setting(plugin, keys[i]);
	}
	if (origin == NULL || *origin == '\0')
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                        "set the server's address first: the token is kept for that site");
		g_object_unref(task);
		return;
	}
	if (value != NULL)
	{
		if (*value == '\0' || strlen(value) > LATTICE_PLUGIN_SECRET_MAX_BYTES || !g_utf8_validate(value, -1, NULL))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a token is 1 to %d bytes of text",
			                        LATTICE_PLUGIN_SECRET_MAX_BYTES);
			g_object_unref(task);
			return;
		}
		/* it goes into a header: no line breaks or other control characters */
		for (p = value; *p != '\0'; p++)
			if ((guchar)*p < 0x20 || (guchar)*p == 0x7f)
			{
				g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
				                        "a token is one line, without control characters");
				g_object_unref(task);
				return;
			}
	}
	store = secret_store(self);
	if (store == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "lattice's secret store is locked: unlock lattice first");
		g_object_unref(task);
		return;
	}
	job = g_new0(SecretJob, 1);
	job->plugin_id = g_strdup(plugin_id);
	job->key = g_strdup(key);
	job->name = secret_name(plugin, key, origin);
	job->value = g_strdup(value);
	g_task_set_task_data(task, job, secret_job_free);
	if (value != NULL)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(value, strlen(value));

		matrix_secret_store_store_async(store, SECRET_ACCOUNT, job->name, bytes, cancellable, on_secret_written, task);
	}
	else
		matrix_secret_store_clear_async(store, SECRET_ACCOUNT, job->name, cancellable, on_secret_written, task);
}

/**
 * lattice_plugin_manager_set_secret_finish:
 * @self: a #LatticePluginManager
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: whether the secret was kept (or forgotten)
 */
gboolean
lattice_plugin_manager_set_secret_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/*
 * load_plan:
 *
 * Main loop, no I/O: the discovery warnings recorded, each plugin's state
 * decided (plugins.disabled, plugins.enable), the turned-on ones granted
 * their capabilities and given a fresh runtime.
 */
static void
load_plan(
	LatticePluginManager *self,
	LoadJob              *job
){
	g_autoptr(GHashTable) grants = NULL;
	g_auto(GStrv) disabled = NULL;
	g_auto(GStrv) enabled = NULL;
	guint i;

	for (i = 0; i < job->warnings->len; i++)
		add_warning(self, "%s", (const gchar *)g_ptr_array_index(job->warnings, i));
	grants = parse_grants(self);
	disabled = lattice_config_get_string_list(self->config, "plugins.disabled");
	enabled = lattice_config_get_string_list(self->config, "plugins.enable");

	for (i = 0; i < job->found->len; i++)
	{
		LatticePlugin *plugin = g_ptr_array_index(job->found, i);
		g_autoptr(GError) error = NULL;
		LoadItem *item;

		/* every plugin's settings, on or off: the page shows them */
		apply_settings(self, plugin);
		if (disabled != NULL && g_strv_contains((const gchar * const *)disabled, lattice_plugin_get_id(plugin)))
		{
			lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_DISABLED, "listed in plugins.disabled");
			continue;
		}
		/* opt-in: a plugin found on disk does nothing until the user
		 * turned it on (and saw what it asks for) */
		if (enabled == NULL || !g_strv_contains((const gchar * const *)enabled, lattice_plugin_get_id(plugin)))
		{
			lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_DISABLED,
			                         "not turned on (Preferences, Plugins; or plugins.enable)");
			continue;
		}
		apply_grants(self, plugin, grants);
		item = g_new0(LoadItem, 1);
		item->plugin = g_object_ref(plugin);
		item->runtime = lattice_plugin_runtime_new_for_name(lattice_plugin_get_runtime(plugin), self->config, &error);
		if (item->runtime == NULL)
			item->error = g_steal_pointer(&error);
		g_ptr_array_add(job->items, item);
	}
}

/*
 * load_prepare:
 *
 * Worker thread (or a blocking caller): each turned-on plugin's store read
 * (when it holds `storage`) and its entry read and compiled, nothing of it
 * run.  Touches only the job, the plugins' manifest data and the storage
 * writer's queue.
 */
static void
load_prepare(
	LatticePluginManager *self,
	LoadJob              *job
){
	guint i;

	for (i = 0; i < job->items->len; i++)
	{
		LoadItem *item = g_ptr_array_index(job->items, i);

		if (item->runtime == NULL)
			continue;
		if (lattice_plugin_has_capability(item->plugin, "storage"))
			item->storage = lattice_plugin_host_storage_load(self, item->plugin, &item->storage_error);
		if (!lattice_plugin_runtime_prepare(item->runtime, item->plugin, &item->error))
			g_clear_object(&item->runtime);
	}
}

/*
 * register_one:
 *
 * One prepared plugin's registration run on the main loop.  A failure is
 * recorded on the plugin (FAILED, with the reason); nothing else changes.
 */
static void
register_one(
	LatticePluginManager *self,
	LoadItem             *item
){
	g_autoptr(GError) error = NULL;
	LatticePlugin *plugin = item->plugin;
	gboolean ok;

	if (item->runtime == NULL)
	{
		lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_FAILED, item->error->message);
		add_warning(self, "plugin %s: %s", lattice_plugin_get_id(plugin), item->error->message);
		return;
	}
	lattice_plugin_set_storage_internal(plugin, item->storage, item->storage_error);
	if (item->storage != NULL && lattice_plugin_has_capability(plugin, "storage"))
	{
		g_autofree gchar *path = lattice_plugin_host_storage_path(plugin);

		storage_follow(self, path);
	}

	self->depth++;
	lattice_plugin_begin_call(plugin, -1, TRUE);
	ok = lattice_plugin_runtime_load(item->runtime, plugin, &error);
	lattice_plugin_take_veto(plugin, NULL);
	lattice_plugin_end_call(plugin);
	self->depth--;

	if (!ok)
	{
		remove_commands_of(self, plugin);
		lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_FAILED, error->message);
		add_warning(self, "plugin %s failed to load", lattice_plugin_get_id(plugin));
		g_ptr_array_set_size(self->pending, 0);
		return;
	}
	lattice_plugin_set_runtime_object(plugin, item->runtime);
	lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_LOADED, NULL);
	flush_effects(self);
}

/*
 * load_finish:
 *
 * Main loop: the plugins listed (in discovery order) and the turned-on
 * ones registered, then ::loaded.
 */
static void
load_finish(
	LatticePluginManager *self,
	LoadJob              *job
){
	guint i;

	for (i = 0; i < job->found->len; i++)
	{
		LatticePlugin *plugin = g_ptr_array_index(job->found, i);

		lattice_plugin_set_manager(plugin, self);
		g_list_store_append(self->plugins, plugin);
	}
	for (i = 0; i < job->items->len; i++)
		register_one(self, g_ptr_array_index(job->items, i));
	self->loaded = TRUE;
	g_signal_emit(self, signals[SIGNAL_LOADED], 0);
}

/**
 * lattice_plugin_manager_load_all:
 * @self: a #LatticePluginManager
 *
 * Unloads everything, then discovers every plugin on the search path and
 * loads those the user turned on (`plugins.enable`, not in
 * `plugins.disabled`), each with the capabilities `plugins.grants` gives
 * it.  `plugins.enabled` FALSE loads (and lists) nothing.  Never fails as
 * a whole: each plugin's outcome is its state, and problems found on the
 * way are in lattice_plugin_manager_get_warnings().
 *
 * This reads plugin directories, manifests, entry scripts and storage
 * files and blocks until it has: it is for command-line tools and tests.
 * A UI uses lattice_plugin_manager_load_all_async().
 */
void
lattice_plugin_manager_load_all(
	LatticePluginManager *self
){
	LoadJob *job;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	g_return_if_fail(self->depth == 0);

	job = load_begin(self);
	if (job == NULL)
	{
		self->loaded = TRUE;
		g_signal_emit(self, signals[SIGNAL_LOADED], 0);
		return;
	}
	load_discover(job);
	load_plan(self, job);
	load_prepare(self, job);
	load_finish(self, job);
	load_job_free(job);
}

/* a job still current: no unload or newer load started since */
static gboolean
load_is_current(
	GTask *task
){
	LatticePluginManager *self = g_task_get_source_object(task);
	LoadJob *job = g_task_get_task_data(task);

	if (job->generation == self->generation && !g_task_return_error_if_cancelled(task))
		return TRUE;
	if (!g_task_had_error(task))
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
		                        "a newer plugin load or unload replaced this one");
	return FALSE;
}

static void
load_prepare_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)cancellable;
	load_prepare(source, data);
	g_task_return_boolean(task, TRUE);
}

static void
on_load_prepared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;

	(void)source;
	(void)result;
	if (!load_is_current(task))
		return;
	load_finish(g_task_get_source_object(task), g_task_get_task_data(task));
	g_task_return_boolean(task, TRUE);
}

static void
load_discover_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	(void)source;
	(void)cancellable;
	load_discover(data);
	g_task_return_boolean(task, TRUE);
}

static void
on_load_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GTask) step = NULL;
	LatticePluginManager *self = LATTICE_PLUGIN_MANAGER(source);

	(void)result;
	if (!load_is_current(task))
		return;
	load_plan(self, g_task_get_task_data(task));

	/* the job is shared by the steps; the outer task owns it */
	step = g_task_new(self, g_task_get_cancellable(task), on_load_prepared, g_object_ref(task));
	g_task_set_task_data(step, g_task_get_task_data(task), NULL);
	g_task_run_in_thread(step, load_prepare_thread);
}

/**
 * lattice_plugin_manager_load_all_async:
 * @self: a #LatticePluginManager
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called once the plugins are loaded
 * @user_data: data for @callback
 *
 * lattice_plugin_manager_load_all() without blocking: directories,
 * manifests, entry scripts and storage files are read (and scripts
 * compiled) on a worker thread; only the plugins' registration runs on the
 * main loop.  Everything is unloaded at once; until the load finishes no
 * plugin is listed or called.  A later load or unload makes this one end
 * with %G_IO_ERROR_CANCELLED, changing nothing.  ::loaded is emitted when
 * it finishes.
 */
void
lattice_plugin_manager_load_all_async(
	LatticePluginManager *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GTask) step = NULL;
	LoadJob *job;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_plugin_manager_load_all_async);
	if (self->depth != 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		                        "plugins cannot be reloaded while a plugin call runs");
		return;
	}
	job = load_begin(self);
	if (job == NULL)
	{
		self->loaded = TRUE;
		g_signal_emit(self, signals[SIGNAL_LOADED], 0);
		g_task_return_boolean(task, TRUE);
		return;
	}
	g_task_set_task_data(task, job, load_job_free);
	step = g_task_new(self, cancellable, on_load_discovered, g_object_ref(task));
	g_task_set_task_data(step, job, NULL);
	g_task_run_in_thread(step, load_discover_thread);
}

/**
 * lattice_plugin_manager_load_all_finish:
 * @self: a #LatticePluginManager
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE once the load finished; %FALSE with
 *   %G_IO_ERROR_CANCELLED when a newer load or an unload replaced it
 */
gboolean
lattice_plugin_manager_load_all_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_plugin_manager_unload_all:
 * @self: a #LatticePluginManager
 *
 * Unloads every plugin and forgets them, their commands and the warnings.
 */
void
lattice_plugin_manager_unload_all(
	LatticePluginManager *self
){
	guint i;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	if (self->plugins == NULL)
		return;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->plugins)); i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);

		lattice_plugin_set_runtime_object(plugin, NULL);
		lattice_plugin_set_manager(plugin, NULL);
	}
	forget_plugin_work(self, NULL);
	g_hash_table_remove_all(self->commands);
	g_list_store_remove_all(self->plugins);
	g_ptr_array_set_size(self->warnings, 0);
	g_ptr_array_set_size(self->pending, 0);
	self->loaded = FALSE;
	self->generation++;
}

/**
 * lattice_plugin_manager_is_loaded:
 * @self: a #LatticePluginManager
 *
 * Returns: %TRUE once lattice_plugin_manager_load_all() ran
 */
gboolean
lattice_plugin_manager_is_loaded(
	LatticePluginManager *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	return self->loaded;
}

/**
 * lattice_plugin_manager_get_plugins:
 * @self: a #LatticePluginManager
 *
 * Returns: (transfer none): a #GListModel of #LatticePlugin: every plugin
 *   discovered, in search order, whatever its state
 */
GListModel *
lattice_plugin_manager_get_plugins(
	LatticePluginManager *self
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	return G_LIST_MODEL(self->plugins);
}

/**
 * lattice_plugin_manager_lookup:
 * @self: a #LatticePluginManager
 * @id: a plugin id
 *
 * Returns: (transfer none) (nullable): the plugin with @id
 */
LatticePlugin *
lattice_plugin_manager_lookup(
	LatticePluginManager *self,
	const gchar          *id
){
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	for (i = 0; id != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(self->plugins)); i++)
	{
		LatticePlugin *plugin = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);

		g_object_unref(plugin); /* the store keeps it alive */
		if (strcmp(lattice_plugin_get_id(plugin), id) == 0)
			return plugin;
	}
	return NULL;
}

/**
 * lattice_plugin_manager_get_warnings:
 * @self: a #LatticePluginManager
 *
 * Returns: (transfer full) (array zero-terminated=1): problems found by
 *   the last load (invalid manifests, shadowed ids, bad grants, plugins
 *   that failed to load)
 */
gchar **
lattice_plugin_manager_get_warnings(
	LatticePluginManager *self
){
	GStrvBuilder *builder;
	GStrv result;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	builder = g_strv_builder_new();
	for (i = 0; i < self->warnings->len; i++)
		g_strv_builder_add(builder, g_ptr_array_index(self->warnings, i));
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return result;
}

/**
 * lattice_plugin_manager_disable:
 * @self: a #LatticePluginManager
 * @id: a plugin id
 * @reason: (nullable): why, shown to the user
 *
 * Unloads a plugin for this session (state
 * %LATTICE_PLUGIN_STATE_DISABLED).  To keep it off across restarts, add
 * it to `plugins.disabled`.
 */
void
lattice_plugin_manager_disable(
	LatticePluginManager *self,
	const gchar          *id,
	const gchar          *reason
){
	LatticePlugin *plugin;

	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	g_return_if_fail(self->depth == 0);
	plugin = lattice_plugin_manager_lookup(self, id);
	if (plugin == NULL)
		return;
	lattice_plugin_set_runtime_object(plugin, NULL);
	remove_commands_of(self, plugin);
	forget_plugin_work(self, plugin);
	lattice_plugin_set_state(plugin, LATTICE_PLUGIN_STATE_DISABLED, reason != NULL ? reason : "disabled");
}

/* ── grants (the consent UI) ─────────────────────────────────────────── */

/**
 * lattice_plugin_capability_describe:
 * @capability: a capability name
 *
 * What granting @capability lets a plugin do, in a sentence a consent
 * dialog can show.
 *
 * Returns: (transfer none): the description ("" for an unknown name)
 */
const gchar *
lattice_plugin_capability_describe(
	const gchar *capability
){
	if (g_strcmp0(capability, "read_messages") == 0)
		return "Read the messages you receive and send (decrypted)";
	if (g_strcmp0(capability, "send_messages") == 0)
		return "Send messages as you, and change the ones you send";
	if (g_strcmp0(capability, "notify") == 0)
		return "Show notifications";
	if (g_strcmp0(capability, "storage") == 0)
		return "Keep its own small data store";
	if (g_strcmp0(capability, "network") == 0)
		return "Connect to these sites over https, through your proxy";
	if (g_strcmp0(capability, "commands") == 0)
		return "Add /commands to the composer";
	if (g_strcmp0(capability, "files") == 0)
		return "Use these files and folders on this computer";
	if (g_strcmp0(capability, "widgets") == 0)
		return "Show widgets on your dashboards and in room sidebars (plain text, links you confirm)";
	if (g_strcmp0(capability, "media") == 0)
		return "Show pictures and GIFs from these sites for you to choose from (your search goes to them); the one "
		       "you choose is downloaded from there and sent to the room as you";
	if (g_strcmp0(capability, "choices") == 0)
		return "Show a window of things to choose from, with buttons; the plugin is told which button you press and "
		       "acts on it (nothing is sent to the room)";
	return "";
}

/* The discovered plugin @id, or NULL. */
static LatticePlugin *
find_plugin(
	LatticePluginManager *self,
	const gchar          *id
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->plugins));
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticePlugin) plugin = g_list_model_get_item(G_LIST_MODEL(self->plugins), i);

		if (g_strcmp0(lattice_plugin_get_id(plugin), id) == 0)
			return plugin;   /* the list keeps it alive */
	}
	return NULL;
}

/* Whether @grant (an entry of plugins.grants) is for @id's @capability. */
static gboolean
grant_is_for(
	const gchar *grant,
	const gchar *id,
	const gchar *capability
){
	gsize id_len = strlen(id);
	gsize cap_len = strlen(capability);

	return strncmp(grant, id, id_len) == 0 && grant[id_len] == ':' &&
	       strncmp(grant + id_len + 1, capability, cap_len) == 0 &&
	       (grant[id_len + 1 + cap_len] == '\0' || grant[id_len + 1 + cap_len] == '@');
}

/**
 * lattice_plugin_manager_is_granted:
 * @self: a #LatticePluginManager
 * @id: a plugin id
 * @capability: a capability name
 *
 * Whether `plugins.grants` gives @id @capability now: for a scoped
 * capability (files, network), approved for exactly what the plugin's
 * manifest reaches now.  A change takes effect when the plugins are
 * loaded again; lattice_plugin_get_granted_capabilities() is what the
 * loaded plugin holds.
 *
 * Returns: %TRUE when the grant is in the configuration
 */
gboolean
lattice_plugin_manager_is_granted(
	LatticePluginManager *self,
	const gchar          *id,
	const gchar          *capability
){
	g_auto(GStrv) grants = NULL;
	g_autofree gchar *want = NULL;
	g_autofree gchar *entry = NULL;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	if (id == NULL || capability == NULL)
		return FALSE;
	grants = lattice_config_get_string_list(self->config, "plugins.grants");
	want = grant_text(find_plugin(self, id), capability);
	entry = g_strdup_printf("%s:%s", id, want);
	return grants != NULL && g_strv_contains((const gchar * const *)grants, entry);
}

/**
 * lattice_plugin_manager_set_granted:
 * @self: a #LatticePluginManager
 * @id: a plugin id (valid, see lattice_plugin_validate_id())
 * @capability: a capability lattice knows
 * @granted: grant it, or take it back
 * @error: return location for a #GError
 *
 * Adds or removes the grant of @capability to @id in `plugins.grants`;
 * every other entry (unknown ones included) is kept as it is.  A scoped
 * capability (files, network) is granted for what the discovered
 * plugin's manifest reaches now (`id:files@fingerprint`): the frontend
 * shows those paths or sites and asks the user first.  Only capabilities
 * the manifest requests are granted when the plugins load again
 * (lattice_plugin_manager_reload()); nothing changes for a running
 * plugin.  The caller saves the configuration.  %LATTICE_ERROR_INVALID
 * for a bad id, an unknown capability, or a scoped grant for a plugin
 * that was not discovered.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_plugin_manager_set_granted(
	LatticePluginManager  *self,
	const gchar           *id,
	const gchar           *capability,
	gboolean               granted,
	GError               **error
){
	g_auto(GStrv) grants = NULL;
	g_autofree gchar *want = NULL;
	g_autofree gchar *entry = NULL;
	g_autoptr(GPtrArray) out = NULL;
	LatticePlugin *plugin;
	gboolean changed = FALSE;
	gboolean present = FALSE;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	if (!lattice_plugin_validate_id(id, NULL) || !lattice_plugin_capability_is_known(capability))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "unknown plugin or capability");
		return FALSE;
	}
	plugin = find_plugin(self, id);
	if (granted && plugin == NULL && (strcmp(capability, "files") == 0 || strcmp(capability, "network") == 0))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "%s is not installed: what %s would reach is unknown", id, capability);
		return FALSE;
	}
	want = grant_text(plugin, capability);
	entry = g_strdup_printf("%s:%s", id, want);
	grants = lattice_config_get_string_list(self->config, "plugins.grants");
	out = g_ptr_array_new();
	for (i = 0; grants != NULL && grants[i] != NULL; i++)
	{
		if (grant_is_for(grants[i], id, capability))
		{
			/* the current grant stays; an outdated or revoked one goes */
			if (granted && strcmp(grants[i], entry) == 0 && !present)
			{
				present = TRUE;
				g_ptr_array_add(out, grants[i]);
			}
			else
				changed = TRUE;
			continue;
		}
		g_ptr_array_add(out, grants[i]);
	}
	if (granted && !present)
	{
		g_ptr_array_add(out, entry);
		changed = TRUE;
	}
	if (!changed)
		return TRUE;
	g_ptr_array_add(out, NULL);
	return lattice_config_set_string_list(self->config, "plugins.grants", (const gchar * const *)out->pdata, error);
}

/**
 * lattice_plugin_manager_is_enabled:
 * @self: a #LatticePluginManager
 * @id: a plugin id
 *
 * Whether the user turned @id on (`plugins.enable`, and not listed in
 * `plugins.disabled`).  Plugins are opt-in: one that was only installed
 * never loads.
 *
 * Returns: %TRUE when it is turned on
 */
gboolean
lattice_plugin_manager_is_enabled(
	LatticePluginManager *self,
	const gchar          *id
){
	g_auto(GStrv) enabled = NULL;
	g_auto(GStrv) disabled = NULL;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	if (id == NULL)
		return FALSE;
	enabled = lattice_config_get_string_list(self->config, "plugins.enable");
	disabled = lattice_config_get_string_list(self->config, "plugins.disabled");
	return enabled != NULL && g_strv_contains((const gchar * const *)enabled, id) &&
	       (disabled == NULL || !g_strv_contains((const gchar * const *)disabled, id));
}

/* @list without @id, and with it when @add. */
static gboolean
edit_id_list(
	LatticePluginManager  *self,
	const gchar           *key,
	const gchar           *id,
	gboolean               add,
	GError               **error
){
	g_auto(GStrv) list = lattice_config_get_string_list(self->config, key);
	g_autoptr(GPtrArray) out = g_ptr_array_new();
	gboolean present = FALSE;
	guint i;

	for (i = 0; list != NULL && list[i] != NULL; i++)
	{
		if (strcmp(list[i], id) == 0)
		{
			present = TRUE;
			if (!add)
				continue;
		}
		g_ptr_array_add(out, list[i]);
	}
	if (add == present)
		return TRUE;
	if (add)
		g_ptr_array_add(out, (gpointer)id);
	g_ptr_array_add(out, NULL);
	return lattice_config_set_string_list(self->config, key, (const gchar * const *)out->pdata, error);
}

/**
 * lattice_plugin_manager_set_enabled:
 * @self: a #LatticePluginManager
 * @id: a plugin id (valid, see lattice_plugin_validate_id())
 * @enabled: turn it on, or off
 * @error: return location for a #GError
 *
 * Turns a plugin on (into `plugins.enable`, out of `plugins.disabled`)
 * or off.  Turning it off also takes back every capability it was
 * granted, so turning it on again asks again.  Turning it on grants
 * nothing: lattice_plugin_manager_approve() does both after the user
 * accepted.  Takes effect when the plugins load again; the caller saves
 * the configuration.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_plugin_manager_set_enabled(
	LatticePluginManager  *self,
	const gchar           *id,
	gboolean               enabled,
	GError               **error
){
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	if (!lattice_plugin_validate_id(id, NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a plugin id");
		return FALSE;
	}
	if (enabled)
		return edit_id_list(self, "plugins.disabled", id, FALSE, error) &&
		       edit_id_list(self, "plugins.enable", id, TRUE, error);
	if (!edit_id_list(self, "plugins.enable", id, FALSE, error))
		return FALSE;
	{
		g_auto(GStrv) grants = lattice_config_get_string_list(self->config, "plugins.grants");
		g_autoptr(GPtrArray) out = g_ptr_array_new();
		g_autofree gchar *prefix = g_strconcat(id, ":", NULL);
		guint i;

		for (i = 0; grants != NULL && grants[i] != NULL; i++)
			if (!g_str_has_prefix(grants[i], prefix))
				g_ptr_array_add(out, grants[i]);
		if (grants == NULL || out->len == g_strv_length(grants))
			return TRUE;
		g_ptr_array_add(out, NULL);
		return lattice_config_set_string_list(self->config, "plugins.grants", (const gchar * const *)out->pdata,
		                                      error);
	}
}

/**
 * lattice_plugin_manager_approve:
 * @self: a #LatticePluginManager
 * @plugin: a discovered plugin
 * @error: return location for a #GError
 *
 * What a frontend calls once the user saw everything @plugin asks for
 * (each capability's description and, for files and network, the paths
 * and sites from lattice_plugin_get_capability_scope()) and accepted:
 * turns it on and grants every capability it requests, for exactly what
 * it reaches now.  Takes effect when the plugins load again; the caller
 * saves the configuration.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_plugin_manager_approve(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	GError               **error
){
	g_auto(GStrv) requested = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	g_return_val_if_fail(LATTICE_IS_PLUGIN(plugin), FALSE);
	requested = lattice_plugin_get_requested_capabilities(plugin);
	for (i = 0; requested != NULL && requested[i] != NULL; i++)
		if (!lattice_plugin_manager_set_granted(self, lattice_plugin_get_id(plugin), requested[i], TRUE, error))
			return FALSE;
	return lattice_plugin_manager_set_enabled(self, lattice_plugin_get_id(plugin), TRUE, error);
}

/**
 * lattice_plugin_manager_get_unapproved:
 * @self: a #LatticePluginManager
 * @plugin: a discovered plugin
 *
 * The capabilities @plugin requests that `plugins.grants` does not give
 * it as it is now: never granted, or (files, network) approved for other
 * paths or sites than its manifest declares now.  A frontend shows a
 * turned-on plugin with any as waiting for approval.
 *
 * Returns: (transfer full) (array zero-terminated=1): the capabilities
 */
gchar **
lattice_plugin_manager_get_unapproved(
	LatticePluginManager *self,
	LatticePlugin        *plugin
){
	g_auto(GStrv) requested = NULL;
	GStrvBuilder *builder;
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	g_return_val_if_fail(LATTICE_IS_PLUGIN(plugin), NULL);
	requested = lattice_plugin_get_requested_capabilities(plugin);
	builder = g_strv_builder_new();
	for (i = 0; requested != NULL && requested[i] != NULL; i++)
		if (!lattice_plugin_manager_is_granted(self, lattice_plugin_get_id(plugin), requested[i]))
			g_strv_builder_add(builder, requested[i]);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/**
 * lattice_plugin_manager_reload:
 * @self: a #LatticePluginManager
 *
 * Unloads every plugin and loads them again with the current
 * configuration (new grants, plugins.disabled).  Refused while a plugin
 * call runs.  Blocks on the disk like lattice_plugin_manager_load_all():
 * a UI uses lattice_plugin_manager_load_all_async(), which reloads too.
 */
void
lattice_plugin_manager_reload(
	LatticePluginManager *self
){
	g_return_if_fail(LATTICE_IS_PLUGIN_MANAGER(self));
	g_return_if_fail(self->depth == 0);
	lattice_plugin_manager_load_all(self);
}

/* ── hooks ───────────────────────────────────────────────────────────── */

/*
 * hook_allowed:
 *
 * Hooks carrying message content are delivered only with `read_messages`,
 * /commands only with `commands`; the rest need nothing.
 */
static gboolean
hook_allowed(
	LatticePlugin     *plugin,
	LatticePluginHook  hook
){
	if (lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED || !lattice_plugin_has_hook(plugin, hook))
		return FALSE;
	switch (hook)
	{
	case LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED:
	case LATTICE_PLUGIN_HOOK_BEFORE_SEND:
		return lattice_plugin_has_capability(plugin, "read_messages");
	case LATTICE_PLUGIN_HOOK_COMMAND:
		return lattice_plugin_has_capability(plugin, "commands");
	case LATTICE_PLUGIN_HOOK_HTTP_RESPONSE:
		return lattice_plugin_has_capability(plugin, "network");
	case LATTICE_PLUGIN_HOOK_FILE_RESULT:
		return lattice_plugin_has_capability(plugin, "files");
	case LATTICE_PLUGIN_HOOK_WIDGET:
	case LATTICE_PLUGIN_HOOK_WIDGET_ACTION:
		return lattice_plugin_has_capability(plugin, "widgets");
	case LATTICE_PLUGIN_HOOK_MEDIA_MORE:
		return lattice_plugin_has_capability(plugin, "media") || lattice_plugin_has_capability(plugin, "choices");
	case LATTICE_PLUGIN_HOOK_CHOICE:
		return lattice_plugin_has_capability(plugin, "choices");
	case LATTICE_PLUGIN_HOOK_ROOM_OPENED:
	case LATTICE_PLUGIN_HOOK_TIMER:
	default:
		return TRUE;
	}
}

/* the payload with "hook" set to the hook's name */
static GVariant *
payload_with_hook(
	GVariant          *payload,
	LatticePluginHook  hook
){
	GVariantDict dict;

	g_variant_dict_init(&dict, payload);
	g_variant_dict_insert_value(&dict, "hook", g_variant_new_string(lattice_plugin_hook_to_string(hook)));
	return g_variant_ref_sink(g_variant_dict_end(&dict));
}

/* a snapshot of the plugin list: a failing plugin may change states mid-loop */
static GPtrArray *
snapshot(
	LatticePluginManager *self
){
	GPtrArray *all;
	guint i;

	all = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(self->plugins)); i++)
		g_ptr_array_add(all, g_list_model_get_item(G_LIST_MODEL(self->plugins), i));
	return all;
}

/**
 * lattice_plugin_manager_dispatch:
 * @self: a #LatticePluginManager
 * @hook: the hook (%LATTICE_PLUGIN_HOOK_MESSAGE_RECEIVED,
 *   %LATTICE_PLUGIN_HOOK_ROOM_OPENED or %LATTICE_PLUGIN_HOOK_TIMER; the
 *   other two have their own entry points)
 * @payload: the event, an `a{sv}` dictionary of strings (`room_id`,
 *   `sender`, `event_id`, `body`, `name`); a floating reference is sunk
 *
 * Calls @hook in every loaded plugin that declares it and may receive it
 * (`read_messages` for message content), in load order.  A plugin that
 * fails is isolated (see #LatticePluginManager::plugin-failed); the rest
 * still run.  Refused while a plugin call is running (re-entrancy).
 *
 * Returns: how many plugins handled the hook successfully
 */
guint
lattice_plugin_manager_dispatch(
	LatticePluginManager *self,
	LatticePluginHook     hook,
	GVariant             *payload
){
	g_autoptr(GVariant) full = NULL;
	g_autoptr(GPtrArray) all = NULL;
	guint handled;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), 0);
	g_return_val_if_fail(payload != NULL && g_variant_is_of_type(payload, G_VARIANT_TYPE_VARDICT), 0);

	g_variant_ref_sink(payload);
	if (self->depth > 0)
	{
		g_variant_unref(payload);
		return 0;
	}
	full = payload_with_hook(payload, hook);
	g_variant_unref(payload);

	handled = 0;
	all = snapshot(self);
	for (i = 0; i < all->len; i++)
	{
		LatticePlugin *plugin = g_ptr_array_index(all, i);

		if (hook_allowed(plugin, hook) && call_plugin(self, plugin, hook, full, NULL, NULL, NULL, NULL))
			handled++;
	}
	return handled;
}

/**
 * lattice_plugin_manager_run_before_send:
 * @self: a #LatticePluginManager
 * @room_id: the room the message goes to
 * @text: the composed text
 * @out_text: (out) (optional) (nullable) (transfer full): the text to
 *   send after every plugin had its turn; %NULL when vetoed
 * @veto_reason: (out) (optional) (nullable) (transfer full): who vetoed
 *   and why, `plugin-id: reason`
 *
 * Runs the `before_send` chain: each loaded plugin with the hook and
 * `read_messages`, in load order, sees the text as the previous one left
 * it.  Any veto (lattice.veto(), or `return false` in Lua) stops the
 * chain and the send.  Replacement text is taken only from a plugin that
 * also holds `send_messages` (rewriting what the user sends is sending
 * as them); from any other it is ignored.  A failing plugin is isolated
 * and skipped; the chain continues.
 *
 * Returns: %TRUE if the message may be sent (as @out_text)
 */
gboolean
lattice_plugin_manager_run_before_send(
	LatticePluginManager  *self,
	const gchar           *room_id,
	const gchar           *text,
	gchar                **out_text,
	gchar                **veto_reason
){
	g_autoptr(GPtrArray) all = NULL;
	g_autofree gchar *current = NULL;
	guint i;

	if (out_text != NULL)
		*out_text = NULL;
	if (veto_reason != NULL)
		*veto_reason = NULL;
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);

	current = g_strdup(text);
	if (self->depth > 0)
	{
		if (out_text != NULL)
			*out_text = g_steal_pointer(&current);
		return TRUE;
	}

	all = snapshot(self);
	for (i = 0; i < all->len; i++)
	{
		LatticePlugin *plugin = g_ptr_array_index(all, i);
		g_autoptr(GVariant) payload = NULL;
		g_autoptr(GVariant) result = NULL;
		g_autofree gchar *reason = NULL;
		GVariantDict dict;
		gboolean vetoed = FALSE;
		gboolean veto_flag = FALSE;
		const gchar *replacement = NULL;

		if (!hook_allowed(plugin, LATTICE_PLUGIN_HOOK_BEFORE_SEND))
			continue;
		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert_value(&dict, "hook", g_variant_new_string("before_send"));
		g_variant_dict_insert_value(&dict, "room_id", g_variant_new_string(room_id != NULL ? room_id : ""));
		g_variant_dict_insert_value(&dict, "body", g_variant_new_string(current));
		payload = g_variant_ref_sink(g_variant_dict_end(&dict));

		if (!call_plugin(self, plugin, LATTICE_PLUGIN_HOOK_BEFORE_SEND, payload, &result, &vetoed, &reason, NULL))
			continue;
		if (result != NULL)
		{
			g_variant_lookup(result, "veto", "b", &veto_flag);
			g_variant_lookup(result, "text", "&s", &replacement);
		}
		if (vetoed || veto_flag)
		{
			if (veto_reason != NULL)
				*veto_reason = g_strdup_printf("%s: %s", lattice_plugin_get_id(plugin),
				                               reason != NULL && *reason != '\0' ? reason : "vetoed");
			return FALSE;
		}
		/*
		 * A replacement changes what leaves as the user: that is sending
		 * as them, not reading, so it counts only from a plugin that
		 * also holds `send_messages`.  With `read_messages` alone the
		 * plugin sees the text and may veto it, and whatever it returns
		 * is ignored: "Read" in the consent dialog must not mean a
		 * plugin can put words (or the messages it read elsewhere) into
		 * what the user sends.  It must be sendable text too.
		 */
		if (replacement != NULL && *replacement != '\0' && strlen(replacement) <= LATTICE_PLUGIN_TEXT_MAX &&
		    lattice_plugin_has_capability(plugin, "send_messages"))
		{
			g_free(current);
			current = g_strdup(replacement);
		}
	}
	if (out_text != NULL)
		*out_text = g_steal_pointer(&current);
	return TRUE;
}

/* ── commands ────────────────────────────────────────────────────────── */

/*
 * split_command:
 *
 * "/name args..." into name and args (leading spaces stripped); FALSE for
 * anything that is not a /command.
 */
static gboolean
split_command(
	const gchar  *line,
	gchar       **name,
	gchar       **args
){
	const gchar *end;

	if (line == NULL || line[0] != '/' || line[1] == '\0' || line[1] == '/' || g_ascii_isspace(line[1]))
		return FALSE;
	end = line + 1;
	while (*end != '\0' && !g_ascii_isspace(*end))
		end++;
	*name = g_strndup(line + 1, (gsize)(end - line - 1));
	while (*end != '\0' && g_ascii_isspace(*end))
		end++;
	*args = g_strdup(end);
	return TRUE;
}

/**
 * lattice_plugin_manager_is_command:
 * @self: a #LatticePluginManager
 * @line: composer text
 *
 * Returns: %TRUE if @line is `/name ...` for a command a loaded plugin
 *   registered
 */
gboolean
lattice_plugin_manager_is_command(
	LatticePluginManager *self,
	const gchar          *line
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	return split_command(line, &name, &args) && g_hash_table_contains(self->commands, name);
}

/**
 * lattice_plugin_manager_run_command:
 * @self: a #LatticePluginManager
 * @room_id: (nullable): the room the command was typed in
 * @line: the composer text, `/name args`
 * @output: (out) (optional) (nullable) (transfer full): text the command
 *   returned for display (never sent)
 * @error: return location for a #GError
 *
 * Runs a plugin command: the owning plugin's `on_command` gets an event
 * with `command` and `args`.  Fails with %LATTICE_ERROR_NOT_FOUND when no
 * plugin registered the command, and with the plugin's error when it
 * failed (a crash also disables the plugin).
 *
 * Returns: %TRUE when the command ran
 */
gboolean
lattice_plugin_manager_run_command(
	LatticePluginManager  *self,
	const gchar           *room_id,
	const gchar           *line,
	gchar                **output,
	GError               **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *args = NULL;
	g_autoptr(GVariant) payload = NULL;
	g_autoptr(GVariant) result = NULL;
	CommandEntry *entry;
	GVariantDict dict;
	const gchar *text = NULL;

	if (output != NULL)
		*output = NULL;
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);

	if (!split_command(line, &name, &args))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "not a /command");
		return FALSE;
	}
	entry = g_hash_table_lookup(self->commands, name);
	if (entry == NULL || !hook_allowed(entry->plugin, LATTICE_PLUGIN_HOOK_COMMAND))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "unknown command /%s", name);
		return FALSE;
	}
	if (self->depth > 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "a plugin is running; try again");
		return FALSE;
	}

	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert_value(&dict, "hook", g_variant_new_string("command"));
	g_variant_dict_insert_value(&dict, "room_id", g_variant_new_string(room_id != NULL ? room_id : ""));
	g_variant_dict_insert_value(&dict, "command", g_variant_new_string(name));
	g_variant_dict_insert_value(&dict, "args", g_variant_new_string(args));
	payload = g_variant_ref_sink(g_variant_dict_end(&dict));

	/* a media picker opens in this room only (lattice.media_picker_open()) */
	lattice_plugin_set_call_room_internal(entry->plugin, room_id);
	if (!call_plugin(self, entry->plugin, LATTICE_PLUGIN_HOOK_COMMAND, payload, &result, NULL, NULL, error))
		return FALSE;
	if (output != NULL && result != NULL && g_variant_lookup(result, "text", "&s", &text))
		*output = g_strdup(text);
	return TRUE;
}

/*
 * widget_payload:
 *
 * The payload of the widget hooks.  The Event fields every runtime has
 * (name: the widget id, args: the instance id, room_id, command: the
 * action id, body: the settings as JSON or the action's payload) and,
 * for Lua, the settings again as a table (config).
 */
static GVariant *
widget_payload(
	const gchar *hook,
	const gchar *widget_id,
	const gchar *instance_id,
	const gchar *room_id,
	const gchar *command,
	const gchar *body,
	GHashTable  *config
){
	GVariantDict dict;
	GVariantBuilder table;

	g_variant_builder_init(&table, G_VARIANT_TYPE("a{ss}"));
	if (config != NULL)
	{
		g_autoptr(GList) keys = g_hash_table_get_keys(config);
		GList *l;

		keys = g_list_sort(keys, (GCompareFunc)strcmp);
		for (l = keys; l != NULL; l = l->next)
			g_variant_builder_add(&table, "{ss}", (const gchar *)l->data,
			                      (const gchar *)g_hash_table_lookup(config, l->data));
	}
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert_value(&dict, "hook", g_variant_new_string(hook));
	g_variant_dict_insert_value(&dict, "name", g_variant_new_string(widget_id));
	g_variant_dict_insert_value(&dict, "args", g_variant_new_string(instance_id));
	g_variant_dict_insert_value(&dict, "room_id", g_variant_new_string(room_id != NULL ? room_id : ""));
	g_variant_dict_insert_value(&dict, "command", g_variant_new_string(command != NULL ? command : ""));
	g_variant_dict_insert_value(&dict, "body", g_variant_new_string(body != NULL ? body : ""));
	g_variant_dict_insert_value(&dict, "config", g_variant_builder_end(&table));
	return g_variant_ref_sink(g_variant_dict_end(&dict));
}

/* the settings as a JSON object of strings */
static gchar *
config_json(
	GHashTable *config
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GList) keys = config != NULL ? g_hash_table_get_keys(config) : NULL;
	GList *l;

	keys = g_list_sort(keys, (GCompareFunc)strcmp);
	json_builder_begin_object(builder);
	for (l = keys; l != NULL; l = l->next)
	{
		json_builder_set_member_name(builder, l->data);
		json_builder_add_string_value(builder, g_hash_table_lookup(config, l->data));
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/* the loaded plugin @plugin_id that may receive @hook, or an error */
static LatticePlugin *
widget_plugin(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	LatticePluginHook      hook,
	GError               **error
){
	LatticePlugin *plugin = plugin_id != NULL ? lattice_plugin_manager_lookup(self, plugin_id) : NULL;

	if (plugin == NULL || !hook_allowed(plugin, hook))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "plugin %s is not on, or may not draw widgets",
		            plugin_id != NULL ? plugin_id : "");
		return NULL;
	}
	if (self->depth > 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "a plugin is running; try again");
		return NULL;
	}
	return plugin;
}

/**
 * lattice_plugin_manager_render_widget:
 * @self: a #LatticePluginManager
 * @plugin_id: the plugin that declares the widget
 * @widget_id: the manifest's widget id
 * @instance_id: the placed widget
 * @room_id: (nullable): its room (a room sidebar widget)
 * @config: (nullable) (element-type utf8 utf8): its settings
 * @json: (out) (optional) (transfer full) (nullable): the data the hook
 *   returned, as JSON (not checked here), or %NULL when it will send it
 *   later with lattice.widget_update() (#LatticePluginManager::widget-update)
 * @error: return location for a #GError, or %NULL
 *
 * Calls the plugin's `widget` hook (needs `widgets`).  A plugin that is
 * off, not granted, or without the widget is %LATTICE_ERROR_NOT_FOUND; a
 * plugin that fails is %LATTICE_ERROR_PLUGIN (and is unloaded).
 *
 * Returns: %TRUE if the hook ran
 */
gboolean
lattice_plugin_manager_render_widget(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *widget_id,
	const gchar           *instance_id,
	const gchar           *room_id,
	GHashTable            *config,
	gchar                **json,
	GError               **error
){
	g_autoptr(GVariant) payload = NULL;
	g_autoptr(GVariant) result = NULL;
	g_autofree gchar *body = NULL;
	LatticePlugin *plugin;
	const gchar *text = NULL;

	if (json != NULL)
		*json = NULL;
	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	g_return_val_if_fail(widget_id != NULL && instance_id != NULL, FALSE);
	plugin = widget_plugin(self, plugin_id, LATTICE_PLUGIN_HOOK_WIDGET, error);
	if (plugin == NULL)
		return FALSE;
	body = config_json(config);
	payload = widget_payload("widget", widget_id, instance_id, room_id, NULL, body, config);
	if (!call_plugin(self, plugin, LATTICE_PLUGIN_HOOK_WIDGET, payload, &result, NULL, NULL, error))
		return FALSE;
	if (json != NULL && result != NULL && g_variant_lookup(result, "text", "&s", &text))
		*json = g_strdup(text);
	return TRUE;
}

/**
 * lattice_plugin_manager_run_widget_action:
 * @self: a #LatticePluginManager
 * @plugin_id: the plugin that drew the widget
 * @widget_id: the manifest's widget id
 * @instance_id: the placed widget
 * @room_id: (nullable): its room
 * @action_id: the action's id (from the widget's data)
 * @payload: (nullable): the action's payload
 * @error: return location for a #GError, or %NULL
 *
 * Calls the plugin's `widget_action` hook (needs `widgets` and the hook);
 * errors as lattice_plugin_manager_render_widget().
 *
 * Returns: %TRUE if the hook ran
 */
gboolean
lattice_plugin_manager_run_widget_action(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *widget_id,
	const gchar           *instance_id,
	const gchar           *room_id,
	const gchar           *action_id,
	const gchar           *payload,
	GError               **error
){
	g_autoptr(GVariant) event = NULL;
	LatticePlugin *plugin;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), FALSE);
	g_return_val_if_fail(widget_id != NULL && instance_id != NULL && action_id != NULL, FALSE);
	plugin = widget_plugin(self, plugin_id, LATTICE_PLUGIN_HOOK_WIDGET_ACTION, error);
	if (plugin == NULL)
		return FALSE;
	event = widget_payload("widget_action", widget_id, instance_id, room_id, action_id, payload, NULL);
	return call_plugin(self, plugin, LATTICE_PLUGIN_HOOK_WIDGET_ACTION, event, NULL, NULL, NULL, error);
}

/* qsort comparator over an array of strings */
static int
compare_strings(
	const void *a,
	const void *b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/**
 * lattice_plugin_manager_list_commands:
 * @self: a #LatticePluginManager
 *
 * Returns: (transfer full) (array zero-terminated=1): the registered
 *   command names (without `/`), sorted
 */
gchar **
lattice_plugin_manager_list_commands(
	LatticePluginManager *self
){
	g_autofree gpointer *keys = NULL;
	GStrvBuilder *builder;
	GStrv result;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	keys = g_hash_table_get_keys_as_array(self->commands, &n);
	builder = g_strv_builder_new();
	for (i = 0; i < n; i++)
		g_strv_builder_add(builder, keys[i]);
	result = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	qsort(result, n, sizeof(gchar *), compare_strings);
	return result;
}

/**
 * lattice_plugin_manager_get_command_description:
 * @self: a #LatticePluginManager
 * @name: a command name, without `/`
 *
 * Returns: (transfer none) (nullable): the description the plugin gave
 */
const gchar *
lattice_plugin_manager_get_command_description(
	LatticePluginManager *self,
	const gchar          *name
){
	CommandEntry *entry;

	g_return_val_if_fail(LATTICE_IS_PLUGIN_MANAGER(self), NULL);
	entry = name != NULL ? g_hash_table_lookup(self->commands, name) : NULL;
	return entry != NULL ? entry->description : NULL;
}

/* ── plugin timers (lattice.set_timer) ───────────────────────────────── */

/* Calls one hook in one plugin, if it may receive it and nothing runs. */
static gboolean
deliver(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	LatticePluginHook     hook,
	GVariant             *payload
){
	g_autoptr(GVariant) full = NULL;
	LatticePlugin *plugin;

	g_variant_ref_sink(payload);
	plugin = lattice_plugin_manager_lookup(self, plugin_id);
	if (plugin == NULL || !hook_allowed(plugin, hook))
	{
		g_variant_unref(payload);
		return FALSE;
	}
	full = payload_with_hook(payload, hook);
	g_variant_unref(payload);
	return call_plugin(self, plugin, hook, full, NULL, NULL, NULL, NULL);
}

static gboolean
on_timer_fired(
	gpointer data
){
	PluginTimer *t = data;
	LatticePluginManager *self = t->manager;
	g_autofree gchar *key = g_strdup_printf("%s\n%s", t->plugin, t->name);
	g_autofree gchar *plugin = g_strdup(t->plugin);
	gboolean repeat = t->repeat;
	GVariantDict dict;

	/* a plugin call runs (re-entrancy): try again in a second */
	if (self->depth > 0)
		return G_SOURCE_CONTINUE;
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", t->name);
	if (!repeat)
	{
		/* one-shot: gone before the call, which may set it again */
		t->source = 0;
		g_hash_table_remove(self->timers, key);
	}
	/*
	 * @t is not read past this line.  The one-shot above is already
	 * freed, and the hook may cancel or replace a repeating timer, which
	 * frees it too.  A timer the plugin sets inside the hook can be given
	 * the very address the old one had, so comparing the table's entry
	 * with @t proves nothing: it once kept this source alive beside the
	 * new timer's own, and that second source outlived the timer it
	 * pointed at.
	 */
	(void)deliver(self, plugin, LATTICE_PLUGIN_HOOK_TIMER, g_variant_dict_end(&dict));
	/* a one-shot never fires again; a repeating one until its timer was
	 * freed, which removes (destroys) this very source */
	if (!repeat)
		return G_SOURCE_REMOVE;
	return g_source_is_destroyed(g_main_current_source()) ? G_SOURCE_REMOVE : G_SOURCE_CONTINUE;
}

/*
 * lattice_plugin_manager_set_timer_internal:
 *
 * lattice.set_timer(name, seconds, repeat): on_timer(ev) runs in the
 * plugin with ev.name after @seconds (1 .. 86400), once or every
 * @seconds.  The same name replaces the timer; at most
 * LATTICE_PLUGIN_MAX_TIMERS per plugin; the plugin must declare the
 * timer hook.  Timers go when the plugin is unloaded, disabled or fails.
 */
gboolean
lattice_plugin_manager_set_timer_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *name,
	gint64                 seconds,
	gboolean               repeat,
	GError               **error
){
	g_autofree gchar *key = NULL;
	PluginTimer *t;
	GHashTableIter iter;
	gpointer value;
	guint count = 0;

	if (!lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_TIMER))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "plugin %s: lattice.set_timer needs the timer hook in the manifest", lattice_plugin_get_id(plugin));
		return FALSE;
	}
	if (seconds < 1 || seconds > 86400)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.set_timer: 1 to 86400 seconds");
		return FALSE;
	}
	key = g_strdup_printf("%s\n%s", lattice_plugin_get_id(plugin), name);
	g_hash_table_iter_init(&iter, self->timers);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (g_strcmp0(((PluginTimer *)value)->plugin, lattice_plugin_get_id(plugin)) == 0)
			count++;
	if (!g_hash_table_contains(self->timers, key) && count >= LATTICE_PLUGIN_MAX_TIMERS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice.set_timer: at most %d timers per plugin",
		            LATTICE_PLUGIN_MAX_TIMERS);
		return FALSE;
	}
	t = g_new0(PluginTimer, 1);
	t->manager = self;
	t->plugin = g_strdup(lattice_plugin_get_id(plugin));
	t->name = g_strdup(name);
	t->repeat = repeat;
	t->source = g_timeout_add_seconds((guint)seconds, on_timer_fired, t);
	g_hash_table_replace(self->timers, g_steal_pointer(&key), t);
	return TRUE;
}

/* lattice.cancel_timer(name): nothing when there is no such timer. */
void
lattice_plugin_manager_cancel_timer_internal(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *name
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", lattice_plugin_get_id(plugin), name);

	g_hash_table_remove(self->timers, key);
}

/* ── the network capability (lattice.http_get) ───────────────────────── */

typedef struct _Fetch
{
	LatticePluginManager *self;    /* ref */
	gchar                *id;
	SoupMessage          *message;
	GInputStream         *stream;
	guint8               *buffer;
	gsize                 got;
	gchar                *error;
	gchar                *origin;   /* with a credential: the site, its secret's name, the header */
	gchar                *secret;
	gchar                *header;
	gchar                *scheme;
	gchar                *as;       /* "header", "query:NAME" or "path" */
} Fetch;

static void
fetch_free(
	Fetch *f
){
	g_object_unref(f->self);
	g_free(f->id);
	g_clear_object(&f->message);
	g_clear_object(&f->stream);
	g_free(f->buffer);
	g_free(f->error);
	g_free(f->origin);
	g_free(f->secret);
	g_free(f->header);
	g_free(f->scheme);
	g_free(f->as);
	g_free(f);
}

static SoupSession *plugin_session(LatticePluginManager *self, GError **error);
static void fetch_next(LatticePluginManager *self, const gchar *plugin_id);

/*
 * end_loading_pickers:
 *
 * @plugin_id failed on an answer that may have been for its open picker: no
 * group of it is left loading for ever.  One whose answer is still to come
 * is filled then all the same.
 */
static void
end_loading_pickers(
	LatticePluginManager *self,
	const gchar          *plugin_id
){
	g_autoptr(GPtrArray) open = g_ptr_array_new_with_free_func(g_object_unref);
	GHashTableIter iter;
	gpointer value;
	guint i;

	/* telling of it may close one */
	g_hash_table_iter_init(&iter, self->pickers);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (g_strcmp0(lattice_media_picker_get_plugin_id(value), plugin_id) == 0)
			g_ptr_array_add(open, g_object_ref(value));
	for (i = 0; i < open->len; i++)
		lattice_media_picker_end_loading_internal(open->pdata[i], "the plugin could not read the answer");
}

/* Hands the answer to the plugin: ev.name = the id, ev.args = the status, ev.body = the text. */
static void
fetch_deliver(
	Fetch *f
){
	PluginRequest *r = g_hash_table_lookup(f->self->requests, f->id);
	g_autofree gchar *plugin = NULL;
	g_autofree gchar *status = NULL;
	g_autofree gchar *text = NULL;
	GVariantDict dict;

	if (r == NULL)
	{
		fetch_free(f);
		return;
	}
	plugin = g_strdup(r->plugin);
	g_hash_table_remove(f->self->requests, f->id);
	/* before the plugin asks for more: who waited longer goes first */
	fetch_next(f->self, plugin);
	status = g_strdup_printf("%u", (f->error == NULL && f->message != NULL) ? soup_message_get_status(f->message) : 0u);
	text = (f->error != NULL) ? g_strdup(f->error)
	                          : g_utf8_make_valid((const gchar *)(f->buffer != NULL ? f->buffer : (guint8 *)""),
	                                              (gssize)f->got);
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", f->id);
	g_variant_dict_insert(&dict, "args", "s", status);
	g_variant_dict_insert(&dict, "body", "s", text);
	/* re-entrancy: a running plugin call means the answer is dropped, never queued without bound */
	if (f->self->depth == 0)
	{
		if (!deliver(f->self, plugin, LATTICE_PLUGIN_HOOK_HTTP_RESPONSE, g_variant_dict_end(&dict)))
			end_loading_pickers(f->self, plugin);
	}
	else
		g_variant_dict_clear(&dict);
	fetch_free(f);
}

static void
on_fetch_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fetch *f = user_data;
	g_autoptr(GError) error = NULL;
	gsize n = 0;

	if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &n, &error))
		f->error = g_strdup(error->message);
	f->got = n;
	fetch_deliver(f);
}

static void
on_fetch_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fetch *f = user_data;
	g_autoptr(GError) error = NULL;
	PluginRequest *r;

	f->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	r = g_hash_table_lookup(f->self->requests, f->id);
	if (f->stream == NULL || r == NULL)
	{
		f->error = g_strdup(error != NULL ? error->message : "cancelled");
		fetch_deliver(f);
		return;
	}
	/* at most LATTICE_PLUGIN_HTTP_MAX_BYTES of the body; the rest is not read */
	f->buffer = g_malloc(LATTICE_PLUGIN_HTTP_MAX_BYTES);
	g_input_stream_read_all_async(f->stream, f->buffer, LATTICE_PLUGIN_HTTP_MAX_BYTES, G_PRIORITY_DEFAULT,
	                              r->cancellable, on_fetch_read, f);
}

/* ── credentials (secret settings) ───────────────────────────────────── */

/* wipes and frees a string that held a credential (NULL-safe) */
static void
wipe_free(
	gchar *text
){
	if (text == NULL)
		return;
	explicit_bzero(text, strlen(text));
	g_free(text);
}

/*
 * fetch_add_secret:
 *
 * Puts the credential where its setting says (`as`): "<scheme> <value>"
 * (the value alone without a scheme) in its header; or, percent-encoded,
 * as the query parameter NAME (`query:NAME`, appended), or in place of
 * every `{key}` path segment (`path`).  The URL with the value in it is
 * the message's only: the request's record (and any log) keeps the
 * plugin's URL, and the strings are wiped.
 */
static void
fetch_add_secret(
	Fetch       *f,
	const gchar *value
){
	GUri *old;
	g_autoptr(GUri) uri = NULL;
	gchar *escaped;
	gchar *line;

	if (f->as == NULL || strcmp(f->as, "header") == 0)
	{
		line = *f->scheme != '\0' ? g_strdup_printf("%s %s", f->scheme, value) : g_strdup(value);
		soup_message_headers_replace(soup_message_get_request_headers(f->message), f->header, line);
		wipe_free(line);
		return;
	}
	old = soup_message_get_uri(f->message);
	escaped = g_uri_escape_string(value, NULL, FALSE);
	if (g_str_has_prefix(f->as, "query:"))
	{
		const gchar *query = g_uri_get_query(old);

		line = (query != NULL && *query != '\0')
		       ? g_strdup_printf("%s&%s=%s", query, f->as + strlen("query:"), escaped)
		       : g_strdup_printf("%s=%s", f->as + strlen("query:"), escaped);
		uri = g_uri_build(G_URI_FLAGS_ENCODED, g_uri_get_scheme(old), NULL, g_uri_get_host(old), g_uri_get_port(old),
		                  g_uri_get_path(old), line, NULL);
	}
	else
	{
		gchar **parts = g_strsplit(g_uri_get_path(old), "{key}", -1);

		line = g_strjoinv(escaped, parts);
		g_strfreev(parts);
		uri = g_uri_build(G_URI_FLAGS_ENCODED, g_uri_get_scheme(old), NULL, g_uri_get_host(old), g_uri_get_port(old),
		                  line, g_uri_get_query(old), NULL);
	}
	soup_message_set_uri(f->message, uri);
	wipe_free(line);
	wipe_free(escaped);
}

static gboolean
fetch_fail_later(
	gpointer data
){
	fetch_deliver(data);
	return G_SOURCE_REMOVE;
}

/*
 * fetch_send:
 *
 * Sends @f through the session of now: reading a credential can take a
 * while (a store being unlocked), and matrix.proxy may have changed since.
 */
static void
fetch_send(
	Fetch          *f,
	PluginRequest  *r
){
	g_autoptr(GError) error = NULL;
	SoupSession *session = plugin_session(f->self, &error);

	if (session == NULL)
	{
		f->error = g_strdup(error->message);
		g_idle_add(fetch_fail_later, f);
		return;
	}
	soup_session_send_async(session, f->message, G_PRIORITY_DEFAULT, r->cancellable, on_fetch_sent, f);
}

static void
on_secret_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Fetch *f = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);
	PluginRequest *r = g_hash_table_lookup(f->self->requests, f->id);
	gsize size = 0;
	const gchar *data = bytes != NULL ? g_bytes_get_data(bytes, &size) : NULL;
	gchar *value;

	if (r == NULL || data == NULL || size == 0 || size > LATTICE_PLUGIN_SECRET_MAX_BYTES)
	{
		f->error = g_strdup_printf("no token saved for %s: set it in the plugin's settings", f->origin);
		fetch_deliver(f);
		return;
	}
	value = g_strndup(data, size);
	fetch_add_secret(f, value);
	g_hash_table_replace(f->self->secrets, g_strdup(f->secret), value);
	fetch_send(f, r);
}

/*
 * fetch_start:
 *
 * Sends @f's request, with the credential its site gets when one of the
 * plugin's secret settings is for that site and saved: from memory once
 * read, else from the secret store first (off the main loop, as the
 * store works).  A store that is locked (the passphrase not given yet)
 * fails the request, saying so; it never goes out without the header
 * the plugin was promised.
 */
static void
fetch_start(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *url,
	Fetch                *f,
	PluginRequest        *r
){
	const gchar *header = NULL;
	const gchar *scheme = NULL;
	const gchar *as = NULL;
	const gchar *key = lattice_plugin_secret_for_url_internal(plugin, url, &header, &scheme, &as);
	const gchar *cached;
	MatrixSecretStore *store;

	if (key == NULL)
	{
		fetch_send(f, r);
		return;
	}
	f->origin = lattice_plugin_origin_from_url(url, FALSE);
	f->secret = secret_name(plugin, key, f->origin);
	f->header = g_strdup(header);
	f->scheme = g_strdup(scheme);
	f->as = g_strdup(as);
	cached = g_hash_table_lookup(self->secrets, f->secret);
	if (cached != NULL)
	{
		fetch_add_secret(f, cached);
		fetch_send(f, r);
		return;
	}
	store = secret_store(self);
	if (store == NULL)
	{
		f->error = g_strdup("the token is in lattice's secret store, which is locked: unlock lattice first");
		g_idle_add(fetch_fail_later, f);
		return;
	}
	matrix_secret_store_lookup_async(store, SECRET_ACCOUNT, f->secret, r->cancellable, on_secret_read, f);
}

/* Ends what still runs in a session that is no longer used. */
static gboolean
abort_session(
	gpointer data
){
	soup_session_abort(SOUP_SESSION(data));
	return G_SOURCE_REMOVE;
}

/*
 * plugin_session:
 *
 * The plugins' session: matrix.proxy (fail closed), no redirects, a
 * timeout.  Made again when matrix.proxy is not the one it was made with,
 * so a proxy set later holds for the next request at once; requests still
 * running through the old one are ended (from an idle: this may be called
 * inside a plugin's call, which their answers must not re-enter).
 */
static SoupSession *
plugin_session(
	LatticePluginManager  *self,
	GError               **error
){
	g_autofree gchar *proxy = NULL;

	proxy = (self->config != NULL) ? lattice_config_get_string(self->config, "matrix.proxy") : NULL;
	if (self->http != NULL)
	{
		if (g_strcmp0(proxy, self->http_proxy) == 0)
			return self->http;
		g_idle_add_full(G_PRIORITY_DEFAULT, abort_session, g_steal_pointer(&self->http), g_object_unref);
		g_clear_pointer(&self->http_proxy, g_free);
	}
	if (proxy != NULL && *proxy != '\0' && !g_str_has_prefix(proxy, "http://") &&
	    !g_str_has_prefix(proxy, "https://") && !g_str_has_prefix(proxy, "socks5://"))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_CONFIG,
		                    "matrix.proxy cannot be used: plugins get no network");
		return NULL;
	}
	/* idle-timeout 0, as matrix-glib and ai-glib: in libsoup 3 a request that
	 * takes a pooled connection just as its idle timer fires can hang or abort */
	self->http = soup_session_new_with_options("timeout", 20, "idle-timeout", 0, "max-conns", 8,
	                                           "user-agent", "lattice-plugin", NULL);
	self->http_proxy = g_strdup(proxy);
	if (proxy != NULL && *proxy != '\0')
	{
		/* a server on this computer is reached directly, never through the proxy */
		static gchar *loopback[] = { "localhost", "*.localhost", "127.0.0.0/8", "::1", NULL };
		g_autoptr(GProxyResolver) resolver = g_simple_proxy_resolver_new(proxy, loopback);

		soup_session_set_proxy_resolver(self->http, resolver);
	}
	return self->http;
}

/* Requests (or, @file, file calls) @plugin has in flight; @waiting: those
 * that wait for one of them to end. */
static guint
count_requests(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	gboolean              file,
	gboolean              waiting
){
	GHashTableIter iter;
	gpointer value;
	guint n = 0;

	g_hash_table_iter_init(&iter, self->requests);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (((PluginRequest *)value)->file == file && (((PluginRequest *)value)->waiting != NULL) == waiting &&
		    g_strcmp0(((PluginRequest *)value)->plugin, plugin_id) == 0)
			n++;
	return n;
}

/*
 * fetch_next:
 *
 * Sends what @plugin_id has waited with longest, as far as there is room.
 * The settings may have changed since it was asked for: a site that is no
 * longer the plugin's gets nothing.
 */
static void
fetch_next(
	LatticePluginManager *self,
	const gchar          *plugin_id
){
	while (count_requests(self, plugin_id, FALSE, FALSE) < LATTICE_PLUGIN_HTTP_MAX_INFLIGHT)
	{
		LatticePlugin *plugin = lattice_plugin_manager_lookup(self, plugin_id);
		PluginRequest *next = NULL;
		GHashTableIter iter;
		gpointer value;
		Fetch *f;

		g_hash_table_iter_init(&iter, self->requests);
		while (g_hash_table_iter_next(&iter, NULL, &value))
		{
			PluginRequest *r = value;

			if (r->waiting != NULL && g_strcmp0(r->plugin, plugin_id) == 0 &&
			    (next == NULL || r->number < next->number))
				next = r;
		}
		if (next == NULL)
			return;
		f = g_steal_pointer(&next->waiting);
		if (plugin == NULL || !lattice_plugin_network_allows_internal(plugin, next->url))
		{
			f->error = g_strdup("the plugin may no longer ask this site");
			g_idle_add(fetch_fail_later, f);
			continue;
		}
		fetch_start(self, plugin, next->url, f, next);
	}
}

/* A new in-flight entry for @plugin; its id is what the result carries. */
static PluginRequest *
add_request(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *what,
	gboolean              file
){
	PluginRequest *r = g_new0(PluginRequest, 1);

	r->manager = self;
	r->plugin = g_strdup(lattice_plugin_get_id(plugin));
	r->number = ++self->next_request;
	r->id = g_strdup_printf("%s-%u", file ? "file" : "req", r->number);
	r->url = g_strdup(what);
	r->file = file;
	r->cancellable = g_cancellable_new();
	g_hash_table_replace(self->requests, g_strdup(r->id), r);
	return r;
}

/*
 * lattice_plugin_manager_http_request_internal:
 * @method: "GET" or "POST"
 * @body: (nullable): the POST body (at most LATTICE_PLUGIN_HTTP_MAX_BYTES)
 * @content_type: (nullable): its type (application/json when NULL)
 *
 * lattice.http_get(url) / lattice.http_post(url, body, type): a request
 * to an https:// URL (no credentials in it) whose origin the manifest's
 * network: list holds, through matrix.proxy, at most
 * LATTICE_PLUGIN_HTTP_MAX_INFLIGHT per plugin at a time (up to
 * LATTICE_PLUGIN_HTTP_MAX_WAITING more wait their turn), redirects not followed
 * (a redirect could leave the approved sites), the answer's body cut to
 * LATTICE_PLUGIN_HTTP_MAX_BYTES; the answer arrives as
 * on_http_response(ev) (ev.name the returned id, ev.args the HTTP status
 * or "0" for a failure, ev.body the text).  The capability is checked by
 * the host function.
 */
gchar *
lattice_plugin_manager_http_request_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *method,
	const gchar           *url,
	const gchar           *body,
	const gchar           *content_type,
	GError               **error
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *checked = NULL;
	const gchar *function = strcmp(method, "POST") == 0 ? "http_post" : "http_get";
	SoupSession *session;
	PluginRequest *r;
	Fetch *f;
	gboolean waits;

	if (!lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_HTTP_RESPONSE))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "plugin %s: lattice.%s needs the http_response hook in the manifest",
		            lattice_plugin_get_id(plugin), function);
		return NULL;
	}
	uri = (url != NULL && strlen(url) <= 2048) ? g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL) : NULL;
	checked = uri != NULL ? lattice_plugin_origin_from_url(url, FALSE) : NULL;
	/* https, or http to this computer only (lattice_plugin_origin_from_url()) */
	if (uri == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0' ||
	    g_uri_get_userinfo(uri) != NULL || checked == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "lattice.%s: an https:// URL (http:// only to this computer), without credentials", function);
		return NULL;
	}
	/* only the sites the user approved */
	if (!lattice_plugin_network_allows_internal(plugin, url))
	{
		g_autofree gchar *origin = lattice_plugin_origin_from_url(url, FALSE);

		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "plugin %s: lattice.%s: %s is not in the manifest's network: list", lattice_plugin_get_id(plugin),
		            function, origin != NULL ? origin : "the site");
		return NULL;
	}
	/* a {key} placeholder goes out only replaced by the site's own secret */
	if (strstr(url, "{key}") != NULL || strstr(url, "%7Bkey%7D") != NULL || strstr(url, "%7bkey%7d") != NULL)
	{
		const gchar *header = NULL;
		const gchar *scheme = NULL;
		const gchar *as = NULL;

		if (lattice_plugin_secret_for_url_internal(plugin, url, &header, &scheme, &as) == NULL ||
		    g_strcmp0(as, "path") != 0 || strstr(url, "{key}") == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
			            "plugin %s: lattice.%s: the URL asks for a {key} no saved secret of this site fills (set "
			            "it in the plugin's settings)", lattice_plugin_get_id(plugin), function);
			return NULL;
		}
	}
	if (body != NULL && strlen(body) > LATTICE_PLUGIN_HTTP_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.%s: the body is over %d bytes", function,
		            LATTICE_PLUGIN_HTTP_MAX_BYTES);
		return NULL;
	}
	if (content_type != NULL &&
	    (strlen(content_type) > 128 || strpbrk(content_type, "\r\n") != NULL || *content_type == '\0'))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.%s: not a content type", function);
		return NULL;
	}
	waits = count_requests(self, lattice_plugin_get_id(plugin), FALSE, FALSE) >= LATTICE_PLUGIN_HTTP_MAX_INFLIGHT;
	if (waits && count_requests(self, lattice_plugin_get_id(plugin), FALSE, TRUE) >= LATTICE_PLUGIN_HTTP_MAX_WAITING)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice.%s: %d requests are waiting already",
		            function, LATTICE_PLUGIN_HTTP_MAX_WAITING);
		return NULL;
	}
	session = plugin_session(self, error);
	if (session == NULL)
		return NULL;

	r = add_request(self, plugin, url, FALSE);
	f = g_new0(Fetch, 1);
	f->self = g_object_ref(self);
	f->id = g_strdup(r->id);
	f->message = soup_message_new_from_uri(method, uri);
	soup_message_add_flags(f->message, SOUP_MESSAGE_NO_REDIRECT);
	if (body != NULL)
	{
		g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));

		soup_message_set_request_body_from_bytes(f->message, content_type != NULL ? content_type : "application/json",
		                                         bytes);
	}
	soup_message_headers_replace(soup_message_get_request_headers(f->message), "Accept", "application/json");
	if (waits)
		r->waiting = f;
	else
		fetch_start(self, plugin, url, f, r);
	return g_strdup(r->id);
}

/* ── media pickers ───────────────────────────────────────────────────── */

/* the picker's "closed": it leaves the open ones */
static void
on_picker_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticePluginManager *self = user_data;

	g_hash_table_remove(self->pickers, lattice_media_picker_get_id(picker));
}

/* Closes @plugin_id's pickers (every one when NULL). */
static void
close_pickers(
	LatticePluginManager *self,
	const gchar          *plugin_id
){
	g_autoptr(GPtrArray) doomed = g_ptr_array_new_with_free_func(g_object_unref);
	GHashTableIter iter;
	gpointer value;
	guint i;

	if (self->pickers == NULL)
		return;
	g_hash_table_iter_init(&iter, self->pickers);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		if (plugin_id == NULL || g_strcmp0(lattice_media_picker_get_plugin_id(value), plugin_id) == 0)
			g_ptr_array_add(doomed, g_object_ref(value));
	/* closing emits ::closed, which removes it from the table */
	for (i = 0; i < doomed->len; i++)
		lattice_media_picker_close(g_ptr_array_index(doomed, i));
}

/* @plugin's open picker @id, or NULL with @error set */
static LatticeMediaPicker *
find_picker(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *function,
	GError               **error
){
	LatticeMediaPicker *picker = id != NULL ? g_hash_table_lookup(self->pickers, id) : NULL;

	if (picker == NULL || g_strcmp0(lattice_media_picker_get_plugin_id(picker), lattice_plugin_get_id(plugin)) != 0)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice.%s: not one of this plugin's open pickers",
		            function);
		return NULL;
	}
	return picker;
}

/*
 * picker_clean:
 *
 * One line of at most @max characters for a picker (a title, a group, a
 * status): valid UTF-8; control characters, line and paragraph
 * separators and bidi overrides and isolates as spaces (a stranger's
 * title cannot reorder what is drawn after it), spaces collapsed and
 * trimmed; "" when nothing is left.  As LatticeUrlPreview cleans.
 */
static gchar *
picker_clean(
	const gchar *text,
	glong        max
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;
	gboolean space;
	glong n;

	valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	out = g_string_new(NULL);
	space = TRUE;
	n = 0;
	for (p = valid; *p != '\0' && n < max; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c) || g_unichar_isspace(c) || c == 0x2028 || c == 0x2029 ||
		    (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069) || c == 0x200e || c == 0x200f)
		{
			if (!space)
			{
				g_string_append_c(out, ' ');
				n++;
			}
			space = TRUE;
			continue;
		}
		g_string_append_unichar(out, c);
		n++;
		space = FALSE;
	}
	while (out->len > 0 && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
	return g_string_free(out, FALSE);
}

/* a group name: one clean line of 1 to 32 characters */
static gchar *
picker_group_name(
	const gchar  *group,
	const gchar  *function,
	GError      **error
){
	g_autofree gchar *clean = NULL;

	if (group == NULL || !g_utf8_validate(group, -1, NULL) || strlen(group) > 256)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.%s: a group is a name of text", function);
		return NULL;
	}
	clean = picker_clean(group, 32);
	if (*clean == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.%s: a group needs a name", function);
		return NULL;
	}
	return g_steal_pointer(&clean);
}

/*
 * lattice_plugin_manager_picker_open_internal:
 *
 * lattice.media_picker_open(title): only inside on_command, for the room
 * the command was typed in.  The plugin's earlier picker closes (one per
 * plugin).  The frontends hear of it once the call returned
 * (::media-picker).  Returns the picker's id.
 */
gchar *
lattice_plugin_manager_picker_open_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	GError               **error
){
	g_autoptr(LatticeMediaPicker) picker = NULL;
	g_autofree gchar *clean = NULL;
	g_autofree gchar *id = NULL;
	const gchar *room;
	PendingEffect *effect;

	room = lattice_plugin_get_call_room_internal(plugin);
	if (lattice_plugin_get_call_hook(plugin) != LATTICE_PLUGIN_HOOK_COMMAND || room == NULL || *room == '\0')
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "lattice.media_picker_open is only available in on_command (a picker opens for the "
		                    "user's command, in its room)");
		return NULL;
	}
	if (title == NULL || !g_utf8_validate(title, -1, NULL) || strlen(title) > 1024)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.media_picker_open: a title of text");
		return NULL;
	}
	/* a closed picker stays in memory until the call's effects went out */
	if (!count_effect(plugin, "media_picker_open", strlen(title), error))
		return NULL;
	clean = picker_clean(title, 120);
	close_pickers(self, lattice_plugin_get_id(plugin));
	id = g_strdup_printf("pick-%u", ++self->next_picker);
	picker = lattice_media_picker_new_internal(self, id, lattice_plugin_get_id(plugin), room, clean);
	g_signal_connect_object(picker, "closed", G_CALLBACK(on_picker_closed), self, G_CONNECT_DEFAULT);
	g_hash_table_replace(self->pickers, g_strdup(id), g_object_ref(picker));

	effect = g_new0(PendingEffect, 1);
	effect->kind = EFFECT_PICKER;
	effect->plugin_id = g_strdup(lattice_plugin_get_id(plugin));
	effect->object = G_OBJECT(g_steal_pointer(&picker));
	g_ptr_array_add(self->pending, effect);
	flush_effects(self);
	return g_steal_pointer(&id);
}

/* lattice.media_picker_group(id, group): a tab shown at once, loading */
gboolean
lattice_plugin_manager_picker_group_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	GError               **error
){
	g_autofree gchar *name = NULL;
	LatticeMediaPicker *picker;

	picker = find_picker(self, plugin, id, "media_picker_group", error);
	if (picker == NULL)
		return FALSE;
	name = picker_group_name(group, "media_picker_group", error);
	if (name == NULL)
		return FALSE;
	return lattice_media_picker_open_group_internal(picker, name, error);
}

/*
 * picker_url_ok:
 *
 * A picture's URL as a request's: https (http only to this computer), a
 * host, no credentials, at most 2048 bytes, no {key} placeholder, and an
 * origin in the plugin's network scope.
 */
static gboolean
picker_url_ok(
	LatticePlugin  *plugin,
	const gchar    *url,
	const gchar    *what,
	GError        **error
){
	g_autoptr(GUri) uri = NULL;
	g_autofree gchar *origin = NULL;

	uri = (url != NULL && strlen(url) <= 2048 && g_utf8_validate(url, -1, NULL))
	      ? g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL) : NULL;
	origin = uri != NULL ? lattice_plugin_origin_from_url(url, FALSE) : NULL;
	if (uri == NULL || origin == NULL || g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0' ||
	    g_uri_get_userinfo(uri) != NULL || strstr(url, "{key}") != NULL || strstr(url, "%7Bkey%7D") != NULL ||
	    strstr(url, "%7bkey%7d") != NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "lattice.media_picker_add: the %s is an https:// URL (http:// only to this computer) of at most "
		            "2048 bytes, without credentials", what);
		return FALSE;
	}
	if (!lattice_plugin_network_allows_internal(plugin, url))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "plugin %s: lattice.media_picker_add: %s is not in the manifest's network: list",
		            lattice_plugin_get_id(plugin), origin);
		return FALSE;
	}
	return TRUE;
}

/*
 * lattice_plugin_manager_picker_add_internal:
 *
 * lattice.media_picker_add(id, group, title, preview_url, url, width,
 * height): both URLs checked like a request's (picker_url_ok()), the
 * title and group cleaned to one line, the size 0 to 65535.
 */
gboolean
lattice_plugin_manager_picker_add_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *title,
	const gchar           *preview_url,
	const gchar           *url,
	gint64                 width,
	gint64                 height,
	GError               **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *clean = NULL;
	LatticeMediaPicker *picker;

	picker = find_picker(self, plugin, id, "media_picker_add", error);
	if (picker == NULL)
		return FALSE;
	name = picker_group_name(group, "media_picker_add", error);
	if (name == NULL)
		return FALSE;
	if (title == NULL || !g_utf8_validate(title, -1, NULL) || strlen(title) > 4096)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.media_picker_add: a title of text");
		return FALSE;
	}
	if (width < 0 || height < 0 || width > LATTICE_MEDIA_MAX_DIMENSION || height > LATTICE_MEDIA_MAX_DIMENSION)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "lattice.media_picker_add: width and height are 0 (unknown) to %d", LATTICE_MEDIA_MAX_DIMENSION);
		return FALSE;
	}
	if (!picker_url_ok(plugin, preview_url, "preview", error) || !picker_url_ok(plugin, url, "picture", error))
		return FALSE;
	clean = picker_clean(title, 200);
	return lattice_media_picker_add_internal(picker, name, clean, preview_url, url, (guint)width, (guint)height,
	                                         error);
}

/*
 * lattice_plugin_manager_picker_done_internal:
 *
 * lattice.media_picker_done(id, group, status, next): the group is done;
 * @status one clean line (at most 200 bytes), @next a token of at most
 * LATTICE_MEDIA_PICKER_MAX_TOKEN printable bytes ("" no more).
 */
gboolean
lattice_plugin_manager_picker_done_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *status,
	const gchar           *next,
	GError               **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *clean = NULL;
	LatticeMediaPicker *picker;
	const gchar *p;

	picker = find_picker(self, plugin, id, "media_picker_done", error);
	if (picker == NULL)
		return FALSE;
	name = picker_group_name(group, "media_picker_done", error);
	if (name == NULL)
		return FALSE;
	if (status == NULL || !g_utf8_validate(status, -1, NULL) || strlen(status) > 4096)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.media_picker_done: a status of text");
		return FALSE;
	}
	if (next == NULL || strlen(next) > LATTICE_MEDIA_PICKER_MAX_TOKEN)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "lattice.media_picker_done: the next token is at most %d bytes", LATTICE_MEDIA_PICKER_MAX_TOKEN);
		return FALSE;
	}
	for (p = next; *p != '\0'; p++)
		if ((guchar)*p < 0x21 || (guchar)*p > 0x7e)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "lattice.media_picker_done: the next token is printable ASCII without spaces");
			return FALSE;
		}
	clean = picker_clean(status, 200);
	return lattice_media_picker_done_internal(picker, name, clean, next, error);
}

/* whether @plugin has an open picker @id (lattice.media_picker_is_open()) */
gboolean
lattice_plugin_manager_picker_is_open_internal(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *id
){
	LatticeMediaPicker *picker = id != NULL ? g_hash_table_lookup(self->pickers, id) : NULL;

	return picker != NULL && g_strcmp0(lattice_media_picker_get_plugin_id(picker), lattice_plugin_get_id(plugin)) == 0 &&
	       !lattice_media_picker_get_closed(picker);
}

/* a card's token: 1 to LATTICE_MEDIA_PICKER_MAX_TOKEN printable ASCII bytes, no spaces */
static gboolean
choice_token_ok(
	const gchar  *token,
	const gchar  *function,
	GError      **error
){
	const gchar *p;

	for (p = token; p != NULL && *p != '\0' && (guchar)*p >= 0x21 && (guchar)*p <= 0x7e; p++)
		;
	if (token == NULL || *token == '\0' || *p != '\0' || p - token > LATTICE_MEDIA_PICKER_MAX_TOKEN)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "lattice.%s: a token is 1 to %d bytes of printable ASCII without spaces", function,
		            LATTICE_MEDIA_PICKER_MAX_TOKEN);
		return FALSE;
	}
	return TRUE;
}

/*
 * choice_actions:
 *
 * The actions a plugin names, one a line ("" none): each one clean line
 * of at most 32 characters, none twice, at most
 * LATTICE_MEDIA_PICKER_MAX_ACTIONS.  NULL with @error set when they are
 * not that; an empty array for none.
 */
static gchar **
choice_actions(
	const gchar  *text,
	const gchar  *function,
	GError      **error
){
	g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_auto(GStrv) lines = NULL;
	guint i;

	if (text == NULL || !g_utf8_validate(text, -1, NULL) || strlen(text) > 1024)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.%s: actions are names of text, one a line",
		            function);
		return NULL;
	}
	lines = g_strsplit(text, "\n", -1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_autofree gchar *name = picker_clean(lines[i], 32);

		if (*name == '\0')
			continue;
		if (g_hash_table_contains(seen, name) || g_hash_table_size(seen) >= LATTICE_MEDIA_PICKER_MAX_ACTIONS)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			            "lattice.%s: at most %d actions, each with a name of its own", function,
			            LATTICE_MEDIA_PICKER_MAX_ACTIONS);
			return NULL;
		}
		g_strv_builder_add(builder, name);
		g_hash_table_add(seen, g_steal_pointer(&name));
	}
	return g_strv_builder_end(builder);
}

/*
 * lattice_plugin_manager_choice_add_internal:
 *
 * lattice.choice_add(id, group, token, title, note, detail, preview_url,
 * actions): a card.  The texts are cleaned to plain lines (title and note
 * 200 characters, the description 1000); the poster's URL is checked as a
 * picture's (picker_url_ok()), "" none.
 */
gboolean
lattice_plugin_manager_choice_add_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *token,
	const gchar           *title,
	const gchar           *note,
	const gchar           *detail,
	const gchar           *preview_url,
	const gchar           *actions,
	GError               **error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *clean_title = NULL;
	g_autofree gchar *clean_note = NULL;
	g_autofree gchar *clean_detail = NULL;
	g_auto(GStrv) names = NULL;
	LatticeMediaPicker *picker;

	picker = find_picker(self, plugin, id, "choice_add", error);
	if (picker == NULL)
		return FALSE;
	name = picker_group_name(group, "choice_add", error);
	if (name == NULL || !choice_token_ok(token, "choice_add", error))
		return FALSE;
	if (title == NULL || note == NULL || detail == NULL || !g_utf8_validate(title, -1, NULL) ||
	    !g_utf8_validate(note, -1, NULL) || !g_utf8_validate(detail, -1, NULL) || strlen(title) > 4096 ||
	    strlen(note) > 4096 || strlen(detail) > 16384)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "lattice.choice_add: a title, a note and a description of text");
		return FALSE;
	}
	if (preview_url == NULL || (*preview_url != '\0' && !picker_url_ok(plugin, preview_url, "preview", error)))
	{
		if (preview_url == NULL)
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.choice_add: a preview URL, or \"\"");
		return FALSE;
	}
	names = choice_actions(actions, "choice_add", error);
	if (names == NULL)
		return FALSE;
	clean_title = picker_clean(title, 200);
	clean_note = picker_clean(note, 200);
	clean_detail = picker_clean(detail, 1000);
	return lattice_media_picker_add_card_internal(picker, name, token, clean_title, clean_note, clean_detail,
	                                              preview_url, (const gchar * const *)names, error);
}

/*
 * lattice_plugin_manager_choice_update_internal:
 *
 * lattice.choice_update(id, token, note, actions): how it went with a
 * card.  A picker the user closed meanwhile is no error: nobody looks.
 */
gboolean
lattice_plugin_manager_choice_update_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *token,
	const gchar           *note,
	const gchar           *actions,
	GError               **error
){
	g_autofree gchar *clean = NULL;
	g_auto(GStrv) names = NULL;
	LatticeMediaPicker *picker;

	if (!choice_token_ok(token, "choice_update", error))
		return FALSE;
	if (note == NULL || !g_utf8_validate(note, -1, NULL) || strlen(note) > 4096)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.choice_update: a note of text");
		return FALSE;
	}
	names = choice_actions(actions, "choice_update", error);
	if (names == NULL)
		return FALSE;
	if (id == NULL || !g_hash_table_contains(self->pickers, id))
		return TRUE;
	picker = find_picker(self, plugin, id, "choice_update", error);
	if (picker == NULL)
		return FALSE;
	clean = picker_clean(note, 200);
	lattice_media_picker_update_card_internal(picker, token, clean, (const gchar * const *)names);
	return TRUE;
}

typedef struct
{
	LatticePluginManager *self;    /* ref */
	LatticeMediaPicker   *picker;  /* ref */
	gchar                *group;
	gchar                *token;
	gchar                *action;  /* a card's (on_choice); NULL for more of a group */
} PickerMore;

static void
picker_more_free(
	PickerMore *m
){
	g_object_unref(m->self);
	g_object_unref(m->picker);
	g_free(m->group);
	g_free(m->token);
	g_free(m->action);
	g_free(m);
}

/* on_media_more(ev), from the main loop; again later while a plugin runs */
static gboolean
on_picker_more(
	gpointer data
){
	PickerMore *m = data;
	GVariantDict dict;

	if (lattice_media_picker_get_closed(m->picker))
		return G_SOURCE_REMOVE;
	if (m->self->depth > 0)
		return G_SOURCE_CONTINUE;
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", lattice_media_picker_get_id(m->picker));
	g_variant_dict_insert(&dict, "args", "s", m->group);
	g_variant_dict_insert(&dict, "body", "s", m->token != NULL ? m->token : "");
	g_variant_dict_insert(&dict, "room_id", "s", lattice_media_picker_get_room_id(m->picker));
	if (!deliver(m->self, lattice_media_picker_get_plugin_id(m->picker), LATTICE_PLUGIN_HOOK_MEDIA_MORE,
	             g_variant_dict_end(&dict)))
		/* refused or failed: the group is not left loading for ever */
		(void)lattice_media_picker_done_internal(m->picker, m->group, "the plugin could not load more", NULL, NULL);
	return G_SOURCE_REMOVE;
}

/* lattice_media_picker_load_more(): the plugin's on_media_more, soon */
void
lattice_plugin_manager_picker_more_internal(
	LatticePluginManager *self,
	LatticeMediaPicker   *picker,
	const gchar          *group,
	const gchar          *token
){
	PickerMore *m = g_new0(PickerMore, 1);

	m->self = g_object_ref(self);
	m->picker = g_object_ref(picker);
	m->group = g_strdup(group);
	m->token = g_strdup(token);
	g_timeout_add_full(G_PRIORITY_DEFAULT, 10, on_picker_more, m, (GDestroyNotify)picker_more_free);
}

/* on_choice(ev), from the main loop; again later while a plugin runs.  It
 * is delivered also when the window was closed right after the click: the
 * user asked for it. */
static gboolean
on_picker_act(
	gpointer data
){
	PickerMore *m = data;
	GVariantDict dict;

	if (m->self->depth > 0)
		return G_SOURCE_CONTINUE;
	g_variant_dict_init(&dict, NULL);
	g_variant_dict_insert(&dict, "name", "s", lattice_media_picker_get_id(m->picker));
	g_variant_dict_insert(&dict, "args", "s", m->token);
	g_variant_dict_insert(&dict, "body", "s", m->action);
	g_variant_dict_insert(&dict, "room_id", "s", lattice_media_picker_get_room_id(m->picker));
	if (!deliver(m->self, lattice_media_picker_get_plugin_id(m->picker), LATTICE_PLUGIN_HOOK_CHOICE,
	             g_variant_dict_end(&dict)))
		/* refused or failed: the card is not left busy for ever */
		lattice_media_picker_update_card_internal(m->picker, m->token, "The plugin could not do it", NULL);
	return G_SOURCE_REMOVE;
}

/* lattice_media_picker_act(): the plugin's on_choice, soon */
void
lattice_plugin_manager_picker_act_internal(
	LatticePluginManager *self,
	LatticeMediaPicker   *picker,
	const gchar          *group,
	const gchar          *token,
	const gchar          *action
){
	PickerMore *m = g_new0(PickerMore, 1);

	m->self = g_object_ref(self);
	m->picker = g_object_ref(picker);
	m->group = g_strdup(group);
	m->token = g_strdup(token);
	m->action = g_strdup(action);
	g_timeout_add_full(G_PRIORITY_DEFAULT, 10, on_picker_act, m, (GDestroyNotify)picker_more_free);
}

/* ── media fetches (pickers' pictures) ───────────────────────────────── */

typedef struct
{
	SoupMessage  *message;
	GInputStream *stream;
	guint8       *buffer;
	gsize         max;
} MediaFetch;

static void
media_fetch_free(
	gpointer data
){
	MediaFetch *f = data;

	g_clear_object(&f->message);
	g_clear_object(&f->stream);
	g_free(f->buffer);
	g_free(f);
}

static void
on_media_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	MediaFetch *f = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	gsize n = 0;

	if (!g_input_stream_read_all_finish(G_INPUT_STREAM(source), result, &n, &error))
		g_task_return_error(task, g_steal_pointer(&error));
	else if (n > f->max)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the picture is over %" G_GSIZE_FORMAT
		                        " bytes", f->max);
	else
		g_task_return_pointer(task, g_bytes_new_take(g_steal_pointer(&f->buffer), n), (GDestroyNotify)g_bytes_unref);
	g_object_unref(task);
}

static void
on_media_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task = user_data;
	MediaFetch *f = g_task_get_task_data(task);
	g_autoptr(GError) error = NULL;
	goffset length;
	guint status;

	f->stream = soup_session_send_finish(SOUP_SESSION(source), result, &error);
	if (f->stream == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	/* only a 200; a redirect is not followed (it could leave the approved sites) */
	status = soup_message_get_status(f->message);
	if (status != SOUP_STATUS_OK)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "the site answered %u", status);
		g_object_unref(task);
		return;
	}
	length = soup_message_headers_get_content_length(soup_message_get_response_headers(f->message));
	if (length > 0 && (guint64)length > f->max)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the picture is over %" G_GSIZE_FORMAT
		                        " bytes", f->max);
		g_object_unref(task);
		return;
	}
	/* one byte more than allowed tells a body that is too large */
	f->buffer = g_malloc(f->max + 1);
	g_input_stream_read_all_async(f->stream, f->buffer, f->max + 1, G_PRIORITY_DEFAULT,
	                              g_task_get_cancellable(task), on_media_read, task);
}

/*
 * lattice_plugin_manager_fetch_media_async_internal:
 *
 * A picker's picture (lattice-media-picker.c): fetched for @plugin_id,
 * which must still be loaded and hold `media` and `network`, from a URL
 * its network scope allows (https, http only to this computer, no
 * credentials, no {key}), through the plugins' session (matrix.proxy,
 * fail closed), redirects not followed, only a 200, at most @max_bytes
 * (LATTICE_ERROR_TOO_LARGE past it, by Content-Length or by reading one
 * byte more).  No credential is ever added: pictures are public.
 */
void
lattice_plugin_manager_fetch_media_async_internal(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	const gchar          *url,
	gsize                 max_bytes,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GUri) uri = NULL;
	LatticePlugin *plugin;
	SoupSession *session;
	MediaFetch *f;
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_plugin_manager_fetch_media_async_internal);
	plugin = lattice_plugin_manager_lookup(self, plugin_id);
	if (plugin == NULL || lattice_plugin_get_state(plugin) != LATTICE_PLUGIN_STATE_LOADED ||
	    (!lattice_plugin_has_capability(plugin, "media") && !lattice_plugin_has_capability(plugin, "choices")) ||
	    !lattice_plugin_has_capability(plugin, "network"))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "the plugin is gone, or no longer holds the permissions for its pictures");
		g_object_unref(task);
		return;
	}
	if (!picker_url_ok(plugin, url, "picture", &error))
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	session = plugin_session(self, &error);
	if (session == NULL)
	{
		g_task_return_error(task, g_steal_pointer(&error));
		g_object_unref(task);
		return;
	}
	uri = g_uri_parse(url, G_URI_FLAGS_ENCODED, NULL);
	f = g_new0(MediaFetch, 1);
	f->max = max_bytes;
	f->message = soup_message_new_from_uri("GET", uri);
	soup_message_add_flags(f->message, SOUP_MESSAGE_NO_REDIRECT);
	soup_message_headers_replace(soup_message_get_request_headers(f->message), "Accept",
	                             "image/gif, image/webp, image/png, image/jpeg");
	g_task_set_task_data(task, f, media_fetch_free);
	soup_session_send_async(session, f->message, G_PRIORITY_DEFAULT, cancellable, on_media_sent, task);
}

/* Returns: (transfer full): the bytes, or NULL with @error set */
GBytes *
lattice_plugin_manager_fetch_media_finish_internal(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── files ───────────────────────────────────────────────────────────── */

typedef enum
{
	FILE_READ,
	FILE_WRITE,
	FILE_APPEND,
	FILE_LIST
} FileOp;

/* One lattice.file_*() call, done on a worker thread. */
typedef struct
{
	FileOp      op;
	gchar      *path;       /* absolute, normalized (lexically) */
	gchar      *text;       /* FILE_WRITE, FILE_APPEND */
	GPtrArray  *scopes;     /* LatticePluginFileScope* (copies) */
	GStrv       protected;  /* lattice's own directories: never reachable */
} FileJob;

typedef struct
{
	LatticePluginManager *self;   /* ref */
	gchar                *id;
} FileCall;

static void
file_scope_copy_free(
	gpointer data
){
	LatticePluginFileScope *scope = data;

	g_free(scope->path);
	g_free(scope);
}

static void
file_job_free(
	gpointer data
){
	FileJob *job = data;

	g_free(job->path);
	g_free(job->text);
	g_clear_pointer(&job->scopes, g_ptr_array_unref);
	g_strfreev(job->protected);
	g_free(job);
}

/* @path is @root or below it (both resolved). */
static gboolean
path_is_under(
	const gchar *path,
	const gchar *root
){
	gsize len = strlen(root);

	if (strcmp(root, "/") == 0)
		return TRUE;
	return strncmp(path, root, len) == 0 && (path[len] == '\0' || path[len] == '/');
}

/*
 * resolve_for_job:
 *
 * The file a job may use, symlinks resolved: for a read or a listing the
 * path itself; for a write the (existing) directory it is in plus the
 * name.  It must be inside a files: scope that allows the access, and
 * outside lattice's own directories.  On the worker thread.
 */
static gchar *
resolve_for_job(
	FileJob  *job,
	GError  **error
){
	g_autofree gchar *real = NULL;
	gboolean write = job->op == FILE_WRITE || job->op == FILE_APPEND;
	guint i;

	if (write)
	{
		g_autofree gchar *dir = g_path_get_dirname(job->path);
		g_autofree gchar *name = g_path_get_basename(job->path);
		g_autofree gchar *real_dir = realpath(dir, NULL);

		if (real_dir == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the folder of %s does not exist", job->path);
			return NULL;
		}
		real = g_build_filename(real_dir, name, NULL);
	}
	else
	{
		real = realpath(job->path, NULL);
		if (real == NULL)
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "%s does not exist", job->path);
			return NULL;
		}
	}
	for (i = 0; job->protected != NULL && job->protected[i] != NULL; i++)
	{
		g_autofree gchar *root = realpath(job->protected[i], NULL);

		if (root != NULL && path_is_under(real, root))
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
			            "%s is lattice's own (its settings, data or plugins): never reachable by a plugin", job->path);
			return NULL;
		}
	}
	for (i = 0; i < job->scopes->len; i++)
	{
		LatticePluginFileScope *scope = g_ptr_array_index(job->scopes, i);
		g_autofree gchar *root = realpath(scope->path, NULL);

		if (root != NULL && path_is_under(real, root) && (!write || scope->write))
			return g_steal_pointer(&real);
	}
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "%s is outside the folders this plugin may %s",
	            job->path, write ? "write" : "read");
	return NULL;
}

static gint
compare_names(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

/* The worker: one file call; the result is the text for ev.body. */
static void
run_file_job(
	GTask        *task,
	gpointer      source_object,
	gpointer      task_data,
	GCancellable *cancellable
){
	FileJob *job = task_data;
	g_autofree gchar *real = NULL;
	GError *error = NULL;
	gint fd;

	real = resolve_for_job(job, &error);
	if (real == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	switch (job->op)
	{
	case FILE_READ:
	{
		struct stat st;
		gchar *data;
		gssize got;
		gsize total = 0;

		/* the last component is never followed: a symlink swapped in
		 * after the check is refused */
		fd = g_open(real, O_RDONLY | O_NOFOLLOW | O_CLOEXEC, 0);
		if (fd < 0 || fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
		{
			if (fd >= 0)
				close(fd);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is not a readable file",
			                        job->path);
			return;
		}
		if (st.st_size > LATTICE_PLUGIN_FILE_MAX_BYTES)
		{
			close(fd);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is over %d bytes", job->path,
			                        LATTICE_PLUGIN_FILE_MAX_BYTES);
			return;
		}
		data = g_malloc((gsize)st.st_size + 1);
		while (total < (gsize)st.st_size && (got = read(fd, data + total, (gsize)st.st_size - total)) > 0)
			total += (gsize)got;
		close(fd);
		data[total] = '\0';
		if (!g_utf8_validate(data, (gssize)total, NULL))
		{
			g_free(data);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s is not UTF-8 text", job->path);
			return;
		}
		g_task_return_pointer(task, data, g_free);
		return;
	}
	case FILE_WRITE:
		/* a temporary file renamed over the name: a reader never sees
		 * half of it, and a symlink at the name is replaced, not followed */
		if (!lattice_file_write_atomic(real, job->text, -1, 0600, &error))
		{
			g_task_return_error(task, error);
			return;
		}
		g_task_return_pointer(task, g_strdup(""), g_free);
		return;
	case FILE_APPEND:
	{
		gsize len = strlen(job->text);
		gsize done = 0;
		gssize wrote;

		fd = g_open(real, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
		if (fd < 0)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s: %s", job->path,
			                        g_strerror(errno));
			return;
		}
		while (done < len && (wrote = write(fd, job->text + done, len - done)) > 0)
			done += (gsize)wrote;
		if (done < len || fsync(fd) != 0)
		{
			close(fd);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: the append failed", job->path);
			return;
		}
		close(fd);
		g_task_return_pointer(task, g_strdup(""), g_free);
		return;
	}
	case FILE_LIST:
	default:
	{
		g_autoptr(GDir) dir = g_dir_open(real, 0, &error);
		g_autoptr(GPtrArray) names = NULL;
		const gchar *name;

		if (dir == NULL)
		{
			g_task_return_error(task, error);
			return;
		}
		names = g_ptr_array_new_with_free_func(g_free);
		while ((name = g_dir_read_name(dir)) != NULL && names->len < LATTICE_PLUGIN_FILE_MAX_ENTRIES)
		{
			g_autofree gchar *full = g_build_filename(real, name, NULL);

			if (!g_utf8_validate(name, -1, NULL))
				continue;
			g_ptr_array_add(names, g_file_test(full, G_FILE_TEST_IS_DIR) ? g_strconcat(name, "/", NULL)
			                                                              : g_strdup(name));
		}
		g_ptr_array_sort(names, compare_names);
		g_ptr_array_add(names, NULL);
		g_task_return_pointer(task, g_strjoinv("\n", (gchar **)names->pdata), g_free);
		return;
	}
	}
}

/* Hands a file call's result to the plugin: ev.name the id, ev.args
 * "ok" or "error", ev.body the text (the content, the listing, or what
 * went wrong). */
static void
on_file_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	FileCall *call = user_data;
	LatticePluginManager *self = call->self;
	PluginRequest *r = g_hash_table_lookup(self->requests, call->id);
	g_autofree gchar *text = NULL;
	g_autofree gchar *plugin = NULL;
	g_autoptr(GError) error = NULL;
	GVariantDict dict;

	text = g_task_propagate_pointer(G_TASK(result), &error);
	if (r != NULL)
	{
		plugin = g_strdup(r->plugin);
		g_hash_table_remove(self->requests, call->id);
		g_variant_dict_init(&dict, NULL);
		g_variant_dict_insert(&dict, "name", "s", call->id);
		g_variant_dict_insert(&dict, "args", "s", error == NULL ? "ok" : "error");
		g_variant_dict_insert(&dict, "body", "s", error == NULL ? text : error->message);
		if (self->depth == 0)
			(void)deliver(self, plugin, LATTICE_PLUGIN_HOOK_FILE_RESULT, g_variant_dict_end(&dict));
		else
			g_variant_dict_clear(&dict);
	}
	g_object_unref(call->self);
	g_free(call->id);
	g_free(call);
}

/* lattice's own directories, which no files: scope ever reaches. */
static GStrv
protected_dirs(
	LatticePluginManager *self
){
	GStrvBuilder *builder = g_strv_builder_new();
	g_auto(GStrv) path = lattice_plugin_manager_get_search_path(self);
	GStrv out;
	guint i;

	g_strv_builder_take(builder, g_build_filename(g_get_user_config_dir(), "lattice", NULL));
	g_strv_builder_take(builder, g_build_filename(g_get_user_data_dir(), "lattice", NULL));
	g_strv_builder_take(builder, g_build_filename(g_get_user_state_dir(), "lattice", NULL));
	g_strv_builder_take(builder, g_build_filename(g_get_user_cache_dir(), "lattice", NULL));
	g_strv_builder_take(builder, lattice_plugin_data_dir_internal(NULL));
	if (self->config != NULL && lattice_config_get_path(self->config) != NULL)
		g_strv_builder_take(builder, g_path_get_dirname(lattice_config_get_path(self->config)));
	for (i = 0; path != NULL && path[i] != NULL; i++)
		g_strv_builder_add(builder, path[i]);
	out = g_strv_builder_end(builder);
	g_strv_builder_unref(builder);
	return out;
}

/*
 * lattice_plugin_manager_file_internal:
 * @op: "read", "write", "append" or "list"
 * @text: (nullable): what to write or append (at most
 *   LATTICE_PLUGIN_FILE_MAX_BYTES)
 *
 * lattice.file_read(path), file_write(path, text), file_append(path,
 * text), file_list(path): done on a worker thread (never the main loop),
 * the result arriving as on_file_result(ev).  The path ("~/..." or
 * absolute, no "." or "..") must resolve inside a files: entry of the
 * manifest that allows the access, and outside lattice's own
 * directories; at most LATTICE_PLUGIN_FILE_MAX_INFLIGHT per plugin.  The
 * capability is checked by the host function.
 *
 * Returns: the id the result carries, or %NULL
 */
gchar *
lattice_plugin_manager_file_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *op,
	const gchar           *path,
	const gchar           *text,
	GError               **error
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GError) local = NULL;
	GPtrArray *scopes;
	PluginRequest *r;
	FileJob *job;
	FileCall *call;
	guint i;

	if (!lattice_plugin_has_hook(plugin, LATTICE_PLUGIN_HOOK_FILE_RESULT))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		            "plugin %s: lattice.file_%s needs the file_result hook in the manifest",
		            lattice_plugin_get_id(plugin), op);
		return NULL;
	}
	if (text != NULL && strlen(text) > LATTICE_PLUGIN_FILE_MAX_BYTES)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.file_%s: over %d bytes", op,
		            LATTICE_PLUGIN_FILE_MAX_BYTES);
		return NULL;
	}
	if (count_requests(self, lattice_plugin_get_id(plugin), TRUE, FALSE) >= LATTICE_PLUGIN_FILE_MAX_INFLIGHT)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "lattice.file_%s: at most %d at a time", op,
		            LATTICE_PLUGIN_FILE_MAX_INFLIGHT);
		return NULL;
	}

	job = g_new0(FileJob, 1);
	job->op = strcmp(op, "read") == 0 ? FILE_READ : strcmp(op, "write") == 0 ? FILE_WRITE
	        : strcmp(op, "append") == 0 ? FILE_APPEND : FILE_LIST;
	job->path = lattice_plugin_normalize_path_internal(path, &local);
	if (job->path == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "lattice.file_%s: %s", op, local->message);
		file_job_free(job);
		return NULL;
	}
	job->text = g_strdup(text != NULL ? text : "");
	job->scopes = g_ptr_array_new_with_free_func(file_scope_copy_free);
	scopes = lattice_plugin_get_file_scopes_internal(plugin);
	for (i = 0; scopes != NULL && i < scopes->len; i++)
	{
		LatticePluginFileScope *scope = g_ptr_array_index(scopes, i);
		LatticePluginFileScope *copy = g_new0(LatticePluginFileScope, 1);

		copy->path = g_strdup(scope->path);
		copy->write = scope->write;
		g_ptr_array_add(job->scopes, copy);
	}
	job->protected = protected_dirs(self);

	r = add_request(self, plugin, job->path, TRUE);
	call = g_new0(FileCall, 1);
	call->self = g_object_ref(self);
	call->id = g_strdup(r->id);
	task = g_task_new(NULL, r->cancellable, on_file_done, call);
	g_task_set_task_data(task, job, file_job_free);
	g_task_run_in_thread(task, run_file_job);
	return g_strdup(r->id);
}

/**
 * lattice_plugin_describe_consent:
 * @self: a #LatticePlugin
 * @capabilities: (nullable) (array zero-terminated=1): the capabilities
 *   asked about, or %NULL for all the plugin requests
 *
 * What the plugin may do once it is allowed @capabilities, for the question
 * every frontend asks before it grants anything: what the plugin says it
 * is, then each capability in words with the folders and sites it reaches.
 * The plugin's own words are plain text, never markup.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_plugin_describe_consent(
	LatticePlugin       *self,
	const gchar * const *capabilities
){
	g_auto(GStrv) requested = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	const gchar * const *list;
	guint i;

	g_return_val_if_fail(LATTICE_IS_PLUGIN(self), NULL);
	if (capabilities == NULL)
	{
		requested = lattice_plugin_get_requested_capabilities(self);
		list = (const gchar * const *)requested;
	}
	else
		list = capabilities;
	if (lattice_plugin_get_description(self) != NULL && *lattice_plugin_get_description(self) != '\0')
		g_string_append_printf(text, "%s\n\n", lattice_plugin_get_description(self));
	if (list == NULL || list[0] == NULL)
	{
		g_string_append(text, "It asks for nothing: it can only run its own code, sandboxed.");
		return g_string_free(g_steal_pointer(&text), FALSE);
	}
	g_string_append(text, "It will be able to:\n");
	for (i = 0; list[i] != NULL; i++)
	{
		g_auto(GStrv) scope = lattice_plugin_get_capability_scope(self, list[i]);
		guint j;

		g_string_append_printf(text, "\n\xe2\x80\xa2 %s", lattice_plugin_capability_describe(list[i]));
		for (j = 0; scope != NULL && scope[j] != NULL; j++)
			g_string_append_printf(text, "\n      %s", scope[j]);
	}
	g_string_append(text, "\n\nNothing else: anything it tries outside this is refused.");
	return g_string_free(g_steal_pointer(&text), FALSE);
}
