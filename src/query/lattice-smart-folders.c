/* lattice-smart-folders.c - saved queries in the room list, and watches
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A smart folder is a named LQL query over `messages` or `attachments`
 * (docs/search/smart-folders.org).  It shows in the room list as a row of
 * its own, above the groups, with a count of its new matches; opening it
 * runs the query in the query pane.  A folder can be watched: after each
 * sync batch has been indexed, its query runs again for what is new and
 * each new match is a notification (LATTICE_NOTIFICATION_REASON_WATCH).
 *
 * Storage.  The folders themselves (id, name, query, icon, watch) are
 * account data (org.lattice.smart_folders, LATTICE_SMART_FOLDERS_EVENT),
 * so every device of the account shows the same ones; an edit is written
 * half a second after the last change, and a list that arrives from
 * another device replaces ours unless an edit of ours still waits (the
 * last writer wins), exactly as the dashboards do.  When each folder was
 * last looked at ("seen") belongs to this device: it is kept in the
 * account's encrypted store (matrix_store_set_value(), key
 * "lattice.smart_folders.seen"), read and written on lattice's I/O thread
 * through a store thread handle, never on the main loop.  The demo keeps
 * everything in memory.
 *
 * The stored list is untrusted (another client of the account, or a
 * homeserver, may have written it):
 *
 *   - the text is at most LATTICE_SMART_FOLDERS_JSON_MAX bytes of UTF-8,
 *     nested at most a few levels; a newer format is not read, and
 *     nothing is written over it from this device;
 *   - every id, name, query and icon is checked, and a folder that fails
 *     (a bad or duplicate id, a query that is not a `messages` or
 *     `attachments` pipeline LQL accepts) is skipped; at most
 *     LATTICE_SMART_FOLDERS_MAX are kept.
 *
 * Counting and watching.  A folder's new matches are the rows of its
 * query restricted to messages after a time, and not the user's own:
 * the restriction goes right after the source (`messages | filter ts >
 * timestamp("...") and mine == FALSE | ...`), where the query engine
 * hands it to the event index (narrow_since() in lattice-query-sources.c)
 * instead of reading history.  The unread count is the rows after the
 * folder's seen time; a watch notifies for rows after its last check (and
 * never for anything older than when this device attached the account),
 * each event once, at most LATTICE_SMART_FOLDER_WATCH_MAX_SHOWN per run
 * and folder, then one "and N more".  Runs happen one query at a time, on
 * the query engine's threads, at most once per
 * LATTICE_SMART_FOLDER_WATCH_INTERVAL seconds after syncs.  While the app
 * lock is closed nothing runs (nothing about a message may leave), and
 * notifications follow notifications.enabled, .sound and .show_content.
 */

#include "lattice.h"
#include "core/lattice-app-groups-private.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-matrix-bridge-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <json-glib/json-glib.h>
#include <string.h>

/* the deepest nesting stored content has ({folders:[{watch:{}}]}) */
#define STORED_MAX_DEPTH (6)

/* milliseconds after the last edit before the list is written */
#define SAVE_DELAY_MS (500)

/* the store key of this device's seen times */
#define SEEN_KEY "lattice.smart_folders.seen"

/* a watch looks this far before its last check for late-indexed messages
 * (each event still notifies once) */
#define WATCH_OVERLAP_USEC (60 * G_USEC_PER_SEC)

/* the most event ids a folder remembers having notified */
#define NOTIFIED_MAX (512)

/* ── LatticeSmartFolder ──────────────────────────────────────────────── */

struct _LatticeSmartFolder
{
	GObject     parent_instance;
	gchar      *id;
	gchar      *name;
	gchar      *query;
	gchar      *icon;      /* nullable */
	gboolean    watch;
	gboolean    quiet;
	guint       unread;
	gint64      seen;      /* real time, microseconds; 0: not known yet */
	gint64      checked;   /* the watch's last check (real time); 0: never */
	GHashTable *notified;  /* event ids a watch showed */
};

G_DEFINE_FINAL_TYPE(LatticeSmartFolder, lattice_smart_folder, G_TYPE_OBJECT)

static void
lattice_smart_folder_finalize(
	GObject *object
){
	LatticeSmartFolder *self = LATTICE_SMART_FOLDER(object);

	g_free(self->id);
	g_free(self->name);
	g_free(self->query);
	g_free(self->icon);
	g_hash_table_unref(self->notified);
	G_OBJECT_CLASS(lattice_smart_folder_parent_class)->finalize(object);
}

static void
lattice_smart_folder_class_init(
	LatticeSmartFolderClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_smart_folder_finalize;
}

static void
lattice_smart_folder_init(
	LatticeSmartFolder *self
){
	self->notified = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/**
 * lattice_smart_folder_get_id:
 * @self: a #LatticeSmartFolder
 *
 * Returns: (transfer none): the folder's id (`[a-z0-9_-]`, at most 32);
 *   its room list row is %LATTICE_SMART_FOLDER_ID_PREFIX and this
 */
const gchar *
lattice_smart_folder_get_id(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), NULL);
	return self->id;
}

/**
 * lattice_smart_folder_get_name:
 * @self: a #LatticeSmartFolder
 *
 * Returns: (transfer none): the name to show (one line, plain text)
 */
const gchar *
lattice_smart_folder_get_name(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), NULL);
	return self->name;
}

/**
 * lattice_smart_folder_get_query:
 * @self: a #LatticeSmartFolder
 *
 * Returns: (transfer none): the LQL query, e.g.
 *   `attachments | filter kind == "image" | sort ts DESC`
 */
const gchar *
lattice_smart_folder_get_query(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), NULL);
	return self->query;
}

/**
 * lattice_smart_folder_get_icon:
 * @self: a #LatticeSmartFolder
 *
 * Returns: (transfer none) (nullable): an icon name (`[a-z0-9-]`), or
 *   %NULL for the default
 */
const gchar *
lattice_smart_folder_get_icon(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), NULL);
	return self->icon;
}

/**
 * lattice_smart_folder_get_watch:
 * @self: a #LatticeSmartFolder
 *
 * Returns: whether new matches notify
 */
gboolean
lattice_smart_folder_get_watch(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), FALSE);
	return self->watch;
}

/**
 * lattice_smart_folder_get_quiet:
 * @self: a #LatticeSmartFolder
 *
 * Returns: whether a watch's notifications are silent (no sound)
 */
gboolean
lattice_smart_folder_get_quiet(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), FALSE);
	return self->quiet;
}

/**
 * lattice_smart_folder_get_unread:
 * @self: a #LatticeSmartFolder
 *
 * Returns: its new matches: rows sent by others after it was last opened
 *   on this device (lattice_smart_folders_mark_seen())
 */
guint
lattice_smart_folder_get_unread(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), 0);
	return self->unread;
}

/**
 * lattice_smart_folder_get_seen:
 * @self: a #LatticeSmartFolder
 *
 * Returns: when it was last opened on this device, in microseconds since
 *   1970 (g_get_real_time()), or 0 while not known yet
 */
gint64
lattice_smart_folder_get_seen(
	LatticeSmartFolder *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDER(self), 0);
	return self->seen;
}

/* ── LatticeSmartFolders ─────────────────────────────────────────────── */

typedef struct
{
	gchar    *id;
	gboolean  watch;
} Job;

struct _LatticeSmartFolders
{
	GObject              parent_instance;
	LatticeApp          *app;             /* weak, nullable */
	GListStore          *folders;         /* LatticeSmartFolder */
	MatrixClient        *client;          /* ref, the account's; NULL: memory only */
	gulong               account_data_id;
	GObject             *bridge;          /* ref: whose ::batch-indexed runs watches */
	gulong               batch_id;
	gulong               active_account_id;
	gulong               rooms_changed_id;
	gchar               *last_written;    /* our last write, to ignore its echo */
	gboolean             newer;           /* the stored list is a newer format: never write */
	gboolean             dirty;
	guint                save_id;
	guint                quiet;           /* > 0 while loading: edits are not saved */
	GHashTable          *seen;            /* folder id -> gint64* (this device) */
	gboolean             seen_loaded;     /* the store was read (or there is none) */
	guint                generation;      /* +1 per account attached (stale answers are dropped) */
	gint64               attached_at;     /* real time: a watch never notifies anything older */
	guint                interval;        /* seconds between runs after syncs */
	gint64               last_pass;       /* monotonic time of the last run after a sync */
	guint                tick_id;
	GQueue              *jobs;            /* Job*: what runs next, one at a time */
	gboolean             busy;
	GCancellable        *cancellable;
};

enum
{
	SIGNAL_CHANGED,
	SIGNAL_UNREAD_CHANGED,
	SIGNAL_SAVE_FAILED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(LatticeSmartFolders, lattice_smart_folders, G_TYPE_OBJECT)

static void schedule_save(LatticeSmartFolders *self);
static void push_rows(LatticeSmartFolders *self);
static void enqueue(LatticeSmartFolders *self, const gchar *id, gboolean watch);
static void save_seen(LatticeSmartFolders *self);

static void
job_free(
	gpointer data
){
	Job *job = data;

	g_free(job->id);
	g_free(job);
}

/* ── checks ──────────────────────────────────────────────────────────── */

/* a folder id: [a-z0-9_-], 1..32 */
static gboolean
valid_id(
	const gchar *id
){
	const gchar *p;
	gsize len = id != NULL ? strlen(id) : 0;

	if (len == 0 || len > 32)
		return FALSE;
	for (p = id; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '_' && *p != '-')
			return FALSE;
	return TRUE;
}

/* an icon name: [a-z0-9-], 1..64 */
static gboolean
valid_icon(
	const gchar *icon
){
	const gchar *p;
	gsize len = icon != NULL ? strlen(icon) : 0;

	if (len == 0 || len > 64)
		return FALSE;
	for (p = icon; *p != '\0'; p++)
		if (!g_ascii_islower(*p) && !g_ascii_isdigit(*p) && *p != '-')
			return FALSE;
	return TRUE;
}

/* @text as one line of at most LATTICE_SMART_FOLDER_NAME_MAX characters,
 * trimmed, control characters as spaces; NULL when blank */
static gchar *
clean_name(
	const gchar *text
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;
	guint n = 0;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	g_strstrip(valid);
	if (valid[0] == '\0')
		return NULL;
	out = g_string_new(NULL);
	for (p = valid; *p != '\0' && n < LATTICE_SMART_FOLDER_NAME_MAX; p = g_utf8_next_char(p), n++)
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(out, g_unichar_iscntrl(c) ? ' ' : c);
	}
	g_strchomp(out->str);
	out->len = strlen(out->str);
	return g_string_free(out, FALSE);
}

/*
 * split_source:
 *
 * Where @query's source ends: the query, past leading blanks, starts with
 * `messages` or `attachments` followed by its end, a blank or `|`.
 * Returns the offset just after the source name, or 0 when it does not.
 */
static gsize
split_source(
	const gchar *query
){
	static const gchar *const sources[] = { "messages", "attachments" };
	const gchar *p = query;
	guint i;

	while (g_ascii_isspace(*p))
		p++;
	for (i = 0; i < G_N_ELEMENTS(sources); i++)
	{
		gsize len = strlen(sources[i]);

		if (strncmp(p, sources[i], len) == 0 &&
		    (p[len] == '\0' || p[len] == '|' || g_ascii_isspace(p[len])))
			return (gsize)(p - query) + len;
	}
	return 0;
}

/*
 * reads_other_sources:
 *
 * Whether @query uses a command that runs a pipeline of its own
 * (`append`, `diff`, `lookup`): such a pipeline names any source,
 * `server_messages` too, and its rows escape the watch's "after the
 * last check" restriction.  Words inside string literals do not count.
 */
static gboolean
reads_other_sources(
	const gchar *query
){
	static const gchar *const nested[] = { "append", "diff", "lookup" };
	const gchar *p = query;
	gboolean in_string = FALSE;

	for (; *p != '\0'; p++)
	{
		guint i;

		if (in_string)
		{
			if (*p == '\\' && p[1] != '\0')
				p++;
			else if (*p == '"')
				in_string = FALSE;
			continue;
		}
		if (*p == '"')
		{
			in_string = TRUE;
			continue;
		}
		if (*p != '|')
			continue;
		/* a command starts after the pipe */
		while (g_ascii_isspace(p[1]))
			p++;
		for (i = 0; i < G_N_ELEMENTS(nested); i++)
		{
			gsize len = strlen(nested[i]);

			if (g_ascii_strncasecmp(p + 1, nested[i], len) == 0 &&
			    !g_ascii_isalnum(p[1 + len]) && p[1 + len] != '_')
				return TRUE;
		}
	}
	return FALSE;
}

static gboolean
check_query(
	LatticeSmartFolders  *self,
	const gchar          *query,
	GError              **error
){
	g_autoptr(GError) local = NULL;

	if (query == NULL || *query == '\0' || strlen(query) > LATTICE_SMART_FOLDER_QUERY_MAX ||
	    !g_utf8_validate(query, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "A smart folder's query is UTF-8 text of 1 to %d bytes", LATTICE_SMART_FOLDER_QUERY_MAX);
		return FALSE;
	}
	if (split_source(query) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A smart folder's query starts with messages or attachments");
		return FALSE;
	}
	if (reads_other_sources(query))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A smart folder's query reads only its own source (no append, diff or lookup)");
		return FALSE;
	}
	if (self->app != NULL && !lattice_query_engine_check(lattice_app_get_query_engine(self->app), query, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The query does not run: %s", local->message);
		return FALSE;
	}
	return TRUE;
}

/* a folder id from a name, unique among the folders */
static gchar *
new_id(
	LatticeSmartFolders *self,
	const gchar         *name
){
	GString *base = g_string_new(NULL);
	g_autofree gchar *base_id = NULL;
	gchar *id;
	const gchar *p;
	guint n = 2;

	for (p = name; *p != '\0' && base->len < 24; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(base, g_ascii_tolower(*p));
		else if (base->len > 0 && base->str[base->len - 1] != '-')
			g_string_append_c(base, '-');
	}
	while (base->len > 0 && base->str[base->len - 1] == '-')
		g_string_truncate(base, base->len - 1);
	if (base->len == 0)
		g_string_append(base, "folder");
	base_id = g_string_free(base, FALSE);
	id = g_strdup(base_id);
	while (lattice_smart_folders_lookup(self, id) != NULL)
	{
		g_free(id);
		id = g_strdup_printf("%s-%u", base_id, n++);
	}
	return id;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_smart_folders_dispose(
	GObject *object
){
	LatticeSmartFolders *self = LATTICE_SMART_FOLDERS(object);

	g_clear_handle_id(&self->save_id, g_source_remove);
	g_clear_handle_id(&self->tick_id, g_source_remove);
	g_cancellable_cancel(self->cancellable);
	if (self->client != NULL)
		g_clear_signal_handler(&self->account_data_id, self->client);
	g_clear_object(&self->client);
	if (self->bridge != NULL)
		g_clear_signal_handler(&self->batch_id, self->bridge);
	g_clear_object(&self->bridge);
	if (self->app != NULL)
	{
		g_clear_signal_handler(&self->active_account_id, self->app);
		g_clear_signal_handler(&self->rooms_changed_id, self->app);
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
		self->app = NULL;
	}
	if (self->jobs != NULL)
		g_queue_clear_full(self->jobs, job_free);
	G_OBJECT_CLASS(lattice_smart_folders_parent_class)->dispose(object);
}

static void
lattice_smart_folders_finalize(
	GObject *object
){
	LatticeSmartFolders *self = LATTICE_SMART_FOLDERS(object);

	g_clear_object(&self->folders);
	g_clear_object(&self->cancellable);
	g_free(self->last_written);
	g_hash_table_unref(self->seen);
	g_queue_free(self->jobs);
	G_OBJECT_CLASS(lattice_smart_folders_parent_class)->finalize(object);
}

static void
lattice_smart_folders_class_init(
	LatticeSmartFoldersClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_smart_folders_dispose;
	object_class->finalize = lattice_smart_folders_finalize;

	/**
	 * LatticeSmartFolders::changed:
	 * @self: the folders
	 *
	 * The folders changed: added, removed, renamed, a query or a watch
	 * changed, or a list arrived from another device.
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
	                                       NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeSmartFolders::unread-changed:
	 * @self: the folders
	 * @id: the folder whose count of new matches changed
	 *
	 * lattice_smart_folder_get_unread() changed (the room list's row is
	 * updated already).
	 */
	signals[SIGNAL_UNREAD_CHANGED] = g_signal_new("unread-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                              NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	/**
	 * LatticeSmartFolders::save-failed:
	 * @self: the folders
	 * @message: why
	 *
	 * The folders could not be stored with the account (too large, or
	 * refused by the homeserver).  They stay as they are on this device.
	 */
	signals[SIGNAL_SAVE_FAILED] = g_signal_new("save-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}

static void
lattice_smart_folders_init(
	LatticeSmartFolders *self
){
	self->folders = g_list_store_new(LATTICE_TYPE_SMART_FOLDER);
	self->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->jobs = g_queue_new();
	self->cancellable = g_cancellable_new();
	self->interval = LATTICE_SMART_FOLDER_WATCH_INTERVAL;
	self->attached_at = g_get_real_time();
	/* in memory (the demo, no account): nothing to read */
	self->seen_loaded = TRUE;
}

/* ── the list ────────────────────────────────────────────────────────── */

/**
 * lattice_smart_folders_get_folders:
 * @self: a #LatticeSmartFolders
 *
 * Returns: (transfer none): a #GListModel of #LatticeSmartFolder, in the
 *   user's order
 */
GListModel *
lattice_smart_folders_get_folders(
	LatticeSmartFolders *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), NULL);
	return G_LIST_MODEL(self->folders);
}

static gint
index_of(
	LatticeSmartFolders *self,
	const gchar         *id
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	guint i;

	for (i = 0; id != NULL && i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);

		if (strcmp(folder->id, id) == 0)
			return (gint)i;
	}
	return -1;
}

/**
 * lattice_smart_folders_lookup:
 * @self: a #LatticeSmartFolders
 * @id: (nullable): a folder's id
 *
 * Returns: (transfer none) (nullable): the folder, or %NULL
 */
LatticeSmartFolder *
lattice_smart_folders_lookup(
	LatticeSmartFolders *self,
	const gchar         *id
){
	gint at;
	LatticeSmartFolder *folder;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), NULL);
	at = index_of(self, id);
	if (at < 0)
		return NULL;
	/* the store holds a reference: transfer none is safe */
	folder = g_list_model_get_item(G_LIST_MODEL(self->folders), (guint)at);
	g_object_unref(folder);
	return folder;
}

/**
 * lattice_smart_folders_find:
 * @self: a #LatticeSmartFolders
 * @name_or_id: (nullable): what the user typed: a folder's id, or its
 *   name (case ignored)
 *
 * For commands that name a folder (`M-x smart-folder-delete Photos`).
 *
 * Returns: (transfer none) (nullable): the folder, or %NULL
 */
LatticeSmartFolder *
lattice_smart_folders_find(
	LatticeSmartFolders *self,
	const gchar         *name_or_id
){
	g_autofree gchar *folded = NULL;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), NULL);
	if (name_or_id == NULL)
		return NULL;
	if (lattice_smart_folders_lookup(self, name_or_id) != NULL)
		return lattice_smart_folders_lookup(self, name_or_id);
	folded = g_utf8_casefold(name_or_id, -1);
	g_strstrip(folded);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);
		g_autofree gchar *name = g_utf8_casefold(folder->name, -1);

		if (strcmp(name, folded) == 0)
			return lattice_smart_folders_lookup(self, folder->id);
	}
	return NULL;
}

/**
 * lattice_smart_folders_check_query:
 * @self: a #LatticeSmartFolders
 * @query: (nullable): LQL text
 * @error: return location for a #GError
 *
 * Whether @query can be a smart folder's: UTF-8 of at most
 * %LATTICE_SMART_FOLDER_QUERY_MAX bytes, a `messages` or `attachments`
 * pipeline, which lattice_query_engine_check() accepts.  Otherwise
 * %LATTICE_ERROR_INVALID, with a message to show.
 *
 * |[<!-- language="C" -->
 * if (!lattice_smart_folders_check_query(folders, "rooms | limit 3", &error))
 *     g_print("%s\n", error->message);  // starts with messages or attachments
 * ]|
 *
 * Returns: whether it can
 */
gboolean
lattice_smart_folders_check_query(
	LatticeSmartFolders  *self,
	const gchar          *query,
	GError              **error
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	return check_query(self, query, error);
}

static void
emit_changed(
	LatticeSmartFolders *self
){
	push_rows(self);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * lattice_smart_folders_add:
 * @self: a #LatticeSmartFolders
 * @name: what to call it (one line, at most %LATTICE_SMART_FOLDER_NAME_MAX
 *   characters)
 * @query: its query (lattice_smart_folders_check_query())
 * @error: return location for a #GError
 *
 * Adds a folder at the end, unwatched, with nothing new in it yet (it is
 * "seen" now on this device).  %LATTICE_ERROR_INVALID for a blank name or
 * a query that cannot be a folder's, or with %LATTICE_SMART_FOLDERS_MAX
 * folders already.  Stored with the account shortly after.
 *
 * |[<!-- language="C" -->
 * LatticeSmartFolder *photos = lattice_smart_folders_add(folders, "Photos",
 *     "attachments | filter kind == \"image\" | sort ts DESC", &error);
 * ]|
 *
 * Returns: (transfer none) (nullable): the folder
 */
LatticeSmartFolder *
lattice_smart_folders_add(
	LatticeSmartFolders  *self,
	const gchar          *name,
	const gchar          *query,
	GError              **error
){
	g_autoptr(LatticeSmartFolder) folder = NULL;
	g_autofree gchar *clean = NULL;
	gint64 *seen;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), NULL);
	clean = clean_name(name);
	if (clean == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "A smart folder needs a name");
		return NULL;
	}
	if (g_list_model_get_n_items(G_LIST_MODEL(self->folders)) >= LATTICE_SMART_FOLDERS_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "There can be at most %d smart folders",
		            LATTICE_SMART_FOLDERS_MAX);
		return NULL;
	}
	if (!check_query(self, query, error))
		return NULL;
	folder = g_object_new(LATTICE_TYPE_SMART_FOLDER, NULL);
	folder->id = new_id(self, clean);
	folder->name = g_steal_pointer(&clean);
	folder->query = g_strdup(query);
	folder->seen = g_get_real_time();
	seen = g_new(gint64, 1);
	*seen = folder->seen;
	g_hash_table_replace(self->seen, g_strdup(folder->id), seen);
	g_list_store_append(self->folders, folder);
	schedule_save(self);
	save_seen(self);
	emit_changed(self);
	enqueue(self, folder->id, FALSE);
	return folder;
}

/* The folder @id, or NULL with LATTICE_ERROR_NOT_FOUND. */
static LatticeSmartFolder *
folder_or_error(
	LatticeSmartFolders  *self,
	const gchar          *id,
	GError              **error
){
	LatticeSmartFolder *folder = lattice_smart_folders_lookup(self, id);

	if (folder == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no such smart folder");
	return folder;
}

/**
 * lattice_smart_folders_rename:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 * @name: its new name
 * @error: return location for a #GError
 *
 * Renames a folder (its id stays).  %LATTICE_ERROR_NOT_FOUND or
 * %LATTICE_ERROR_INVALID (a blank name).
 *
 * |[<!-- language="C" -->
 * lattice_smart_folders_rename(folders, "photos", "Pictures", &error);
 * ]|
 *
 * Returns: %TRUE when done
 */
gboolean
lattice_smart_folders_rename(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *name,
	GError              **error
){
	LatticeSmartFolder *folder;
	g_autofree gchar *clean = NULL;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	folder = folder_or_error(self, id, error);
	if (folder == NULL)
		return FALSE;
	clean = clean_name(name);
	if (clean == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "A smart folder needs a name");
		return FALSE;
	}
	if (g_strcmp0(clean, folder->name) == 0)
		return TRUE;
	g_free(folder->name);
	folder->name = g_steal_pointer(&clean);
	schedule_save(self);
	emit_changed(self);
	return TRUE;
}

/**
 * lattice_smart_folders_update:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 * @query: its new query (lattice_smart_folders_check_query())
 * @error: return location for a #GError
 *
 * Changes a folder's query; its count of new matches is made again.
 * %LATTICE_ERROR_NOT_FOUND or %LATTICE_ERROR_INVALID (the folder keeps
 * its query).
 *
 * |[<!-- language="C" -->
 * lattice_smart_folders_update(folders, "photos",
 *     "attachments | filter kind == \"image\" and room == \"Hikes\"", &error);
 * ]|
 *
 * Returns: %TRUE when done
 */
gboolean
lattice_smart_folders_update(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *query,
	GError              **error
){
	LatticeSmartFolder *folder;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	folder = folder_or_error(self, id, error);
	if (folder == NULL || !check_query(self, query, error))
		return FALSE;
	if (strcmp(query, folder->query) == 0)
		return TRUE;
	g_free(folder->query);
	folder->query = g_strdup(query);
	schedule_save(self);
	emit_changed(self);
	enqueue(self, folder->id, FALSE);
	return TRUE;
}

/**
 * lattice_smart_folders_set_icon:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 * @icon: (nullable): an icon name (`[a-z0-9-]`, e.g. `image-x-generic`),
 *   or %NULL for the default
 * @error: return location for a #GError
 *
 * Returns: %TRUE when done (%LATTICE_ERROR_INVALID for a bad name)
 */
gboolean
lattice_smart_folders_set_icon(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *icon,
	GError              **error
){
	LatticeSmartFolder *folder;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	folder = folder_or_error(self, id, error);
	if (folder == NULL)
		return FALSE;
	if (icon != NULL && !valid_icon(icon))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "An icon name is 1 to 64 of a-z, 0-9 and -");
		return FALSE;
	}
	if (g_strcmp0(icon, folder->icon) == 0)
		return TRUE;
	g_free(folder->icon);
	folder->icon = g_strdup(icon);
	schedule_save(self);
	emit_changed(self);
	return TRUE;
}

/**
 * lattice_smart_folders_set_watch:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 * @enabled: whether new matches notify
 * @quiet: whether those notifications are silent
 * @error: return location for a #GError
 *
 * Watches a folder, or stops.  A watch notifies only for what arrives
 * after it is turned on; notifications.enabled, notifications.sound,
 * notifications.show_content and the app lock apply as to messages.
 *
 * |[<!-- language="C" -->
 * lattice_smart_folders_set_watch(folders, "deploys", TRUE, FALSE, &error);
 * ]|
 *
 * Returns: %TRUE when done (%LATTICE_ERROR_NOT_FOUND)
 */
gboolean
lattice_smart_folders_set_watch(
	LatticeSmartFolders  *self,
	const gchar          *id,
	gboolean              enabled,
	gboolean              quiet,
	GError              **error
){
	LatticeSmartFolder *folder;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	folder = folder_or_error(self, id, error);
	if (folder == NULL)
		return FALSE;
	if (folder->watch == !!enabled && folder->quiet == !!quiet)
		return TRUE;
	if (enabled && !folder->watch)
		folder->checked = g_get_real_time();
	folder->watch = !!enabled;
	folder->quiet = !!quiet;
	schedule_save(self);
	emit_changed(self);
	return TRUE;
}

/**
 * lattice_smart_folders_remove:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 *
 * Removes a folder (from every device of the account, once stored).
 *
 * Returns: %FALSE if there is no such folder
 */
gboolean
lattice_smart_folders_remove(
	LatticeSmartFolders *self,
	const gchar         *id
){
	gint at;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	at = index_of(self, id);
	if (at < 0)
		return FALSE;
	g_hash_table_remove(self->seen, id);
	g_list_store_remove(self->folders, (guint)at);
	schedule_save(self);
	save_seen(self);
	emit_changed(self);
	return TRUE;
}

/* ── JSON ────────────────────────────────────────────────────────────── */

static gboolean
nesting_ok(
	const gchar *json,
	guint        max
){
	gboolean in_string = FALSE;
	gboolean escaped = FALSE;
	guint depth = 0;
	const gchar *p;

	for (p = json; *p != '\0'; p++)
	{
		if (in_string)
		{
			if (escaped)
				escaped = FALSE;
			else if (*p == '\\')
				escaped = TRUE;
			else if (*p == '"')
				in_string = FALSE;
			continue;
		}
		if (*p == '"')
			in_string = TRUE;
		else if (*p == '[' || *p == '{')
		{
			if (++depth > max)
				return FALSE;
		}
		else if ((*p == ']' || *p == '}') && depth > 0)
			depth--;
	}
	return TRUE;
}

static const gchar *
obj_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = json_object_get_member(object, name);

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

static gboolean
obj_bool(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
	       json_node_get_boolean(node);
}

/* a folder read from stored JSON, or NULL when it fails a check */
static LatticeSmartFolder *
folder_from_json(
	LatticeSmartFolders *self,
	JsonNode            *node
){
	g_autoptr(LatticeSmartFolder) folder = NULL;
	JsonObject *object;
	JsonNode *watch;
	const gchar *id;
	const gchar *query;
	const gchar *icon;
	gchar *name;

	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
		return NULL;
	object = json_node_get_object(node);
	id = obj_string(object, "id");
	query = obj_string(object, "query");
	icon = obj_string(object, "icon");
	name = clean_name(obj_string(object, "name"));
	if (!valid_id(id) || name == NULL || !check_query(self, query, NULL))
	{
		g_free(name);
		return NULL;
	}
	folder = g_object_new(LATTICE_TYPE_SMART_FOLDER, NULL);
	folder->id = g_strdup(id);
	folder->name = name;
	folder->query = g_strdup(query);
	folder->icon = valid_icon(icon) ? g_strdup(icon) : NULL;
	watch = json_object_get_member(object, "watch");
	if (watch != NULL && JSON_NODE_HOLDS_OBJECT(watch))
	{
		folder->watch = obj_bool(json_node_get_object(watch), "enabled");
		folder->quiet = obj_bool(json_node_get_object(watch), "quiet");
	}
	return g_steal_pointer(&folder);
}

/**
 * lattice_smart_folders_load_json:
 * @self: a #LatticeSmartFolders
 * @json: stored folders (the content of %LATTICE_SMART_FOLDERS_EVENT)
 * @error: return location for a #GError, or %NULL
 *
 * Replaces the folders with stored ones, read as untrusted (the format
 * and every check are in docs/search/smart-folders.org).  A folder with
 * the same id keeps its count of new matches and this device's seen
 * time.  Text that is not a list of folders (not JSON, not an object,
 * over %LATTICE_SMART_FOLDERS_JSON_MAX bytes, nested too deep) is
 * %LATTICE_ERROR_INVALID; a newer format is %LATTICE_ERROR_NOT_SUPPORTED
 * and, for an account, nothing is written over it from this device.
 * Either way the folders stay as they were.  Folders that fail a check
 * are skipped.
 *
 * |[<!-- language="C" -->
 * lattice_smart_folders_load_json(folders,
 *     "{\"version\":1,\"folders\":[{\"id\":\"photos\",\"name\":\"Photos\","
 *     "\"query\":\"attachments | filter kind == \\\"image\\\"\"}]}", &error);
 * ]|
 *
 * Returns: %TRUE if the folders were read
 */
gboolean
lattice_smart_folders_load_json(
	LatticeSmartFolders  *self,
	const gchar          *json,
	GError              **error
){
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) local = NULL;
	g_autoptr(GPtrArray) kept = NULL;
	JsonObject *root;
	JsonNode *node;
	JsonNode *list;
	JsonNode *version;
	gboolean added_seen = FALSE;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);

	/* text that can be a list of folders */
	if (json == NULL || strlen(json) > LATTICE_SMART_FOLDERS_JSON_MAX || !g_utf8_validate(json, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "Stored smart folders are UTF-8 of at most %d bytes", LATTICE_SMART_FOLDERS_JSON_MAX);
		return FALSE;
	}
	if (!nesting_ok(json, STORED_MAX_DEPTH))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The stored smart folders are nested too deep");
		return FALSE;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The stored smart folders are not JSON: %s",
		            local->message);
		return FALSE;
	}
	node = json_parser_get_root(parser);
	if (node == NULL || !JSON_NODE_HOLDS_OBJECT(node))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "The stored smart folders are not an object");
		return FALSE;
	}
	root = json_node_get_object(node);
	version = json_object_get_member(root, "version");
	if (version != NULL && JSON_NODE_HOLDS_VALUE(version) && json_node_get_value_type(version) == G_TYPE_INT64 &&
	    json_node_get_int(version) > LATTICE_SMART_FOLDERS_VERSION)
	{
		self->newer = TRUE;
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		            "The smart folders were stored by a newer lattice (format %" G_GINT64_FORMAT ")",
		            json_node_get_int(version));
		return FALSE;
	}
	self->newer = FALSE;

	/* the folders, keeping what this device knows of those that stay */
	kept = g_ptr_array_new_with_free_func(g_object_unref);
	list = json_object_get_member(root, "folders");
	n = (list != NULL && JSON_NODE_HOLDS_ARRAY(list)) ? json_array_get_length(json_node_get_array(list)) : 0;
	for (i = 0; i < n && kept->len < LATTICE_SMART_FOLDERS_MAX; i++)
	{
		LatticeSmartFolder *folder = folder_from_json(self, json_array_get_element(json_node_get_array(list), i));
		LatticeSmartFolder *old;
		guint j;
		gboolean duplicate = FALSE;

		if (folder == NULL)
			continue;
		for (j = 0; j < kept->len && !duplicate; j++)
			duplicate = strcmp(((LatticeSmartFolder *)g_ptr_array_index(kept, j))->id, folder->id) == 0;
		if (duplicate)
		{
			g_object_unref(folder);
			continue;
		}
		old = lattice_smart_folders_lookup(self, folder->id);
		if (old != NULL)
		{
			folder->unread = g_strcmp0(old->query, folder->query) == 0 ? old->unread : 0;
			folder->seen = old->seen;
			folder->checked = old->checked;
			g_hash_table_unref(folder->notified);
			folder->notified = g_hash_table_ref(old->notified);
		}
		else if (g_hash_table_contains(self->seen, folder->id))
			folder->seen = *(gint64 *)g_hash_table_lookup(self->seen, folder->id);
		else if (self->seen_loaded)
		{
			/* new to this device (made on another one): nothing new in it yet */
			gint64 *time = g_new(gint64, 1);

			folder->seen = *time = g_get_real_time();
			g_hash_table_replace(self->seen, g_strdup(folder->id), time);
			added_seen = TRUE;
		}
		if (folder->watch && folder->checked == 0)
			folder->checked = self->attached_at;
		g_ptr_array_add(kept, folder);
	}
	self->quiet++;
	g_list_store_splice(self->folders, 0, g_list_model_get_n_items(G_LIST_MODEL(self->folders)), kept->pdata,
	                    kept->len);
	self->quiet--;
	self->dirty = FALSE;
	emit_changed(self);
	if (added_seen)
		save_seen(self);
	/* what changed is counted again */
	for (i = 0; i < kept->len; i++)
		enqueue(self, ((LatticeSmartFolder *)g_ptr_array_index(kept, i))->id, FALSE);
	return TRUE;
}

/**
 * lattice_smart_folders_to_json:
 * @self: a #LatticeSmartFolders
 *
 * The folders as stored (the content of %LATTICE_SMART_FOLDERS_EVENT):
 *
 * |[<!-- language="json" -->
 * {"version": 1, "folders": [
 *   {"id": "photos", "name": "Photos", "icon": "image-x-generic",
 *    "query": "attachments | filter kind == \"image\" | sort ts DESC",
 *    "watch": {"enabled": true, "quiet": false}}]}
 * ]|
 *
 * Returns: (transfer full): the JSON text
 */
gchar *
lattice_smart_folders_to_json(
	LatticeSmartFolders *self
){
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	guint n;
	guint i;

	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), NULL);
	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, LATTICE_SMART_FOLDERS_VERSION);
	json_builder_set_member_name(builder, "folders");
	json_builder_begin_array(builder);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);

		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "id");
		json_builder_add_string_value(builder, folder->id);
		json_builder_set_member_name(builder, "name");
		json_builder_add_string_value(builder, folder->name);
		json_builder_set_member_name(builder, "query");
		json_builder_add_string_value(builder, folder->query);
		if (folder->icon != NULL)
		{
			json_builder_set_member_name(builder, "icon");
			json_builder_add_string_value(builder, folder->icon);
		}
		json_builder_set_member_name(builder, "watch");
		json_builder_begin_object(builder);
		json_builder_set_member_name(builder, "enabled");
		json_builder_add_boolean_value(builder, folder->watch);
		if (folder->quiet)
		{
			json_builder_set_member_name(builder, "quiet");
			json_builder_add_boolean_value(builder, TRUE);
		}
		json_builder_end_object(builder);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	return json_to_string(root, FALSE);
}

/* ── saving with the account ─────────────────────────────────────────── */

static void
on_saved(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeSmartFolders) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!matrix_client_set_account_data_finish(MATRIX_CLIENT(source), result, &error))
	{
		g_warning("could not store the smart folders: %s", error->message);
		g_signal_emit(self, signals[SIGNAL_SAVE_FAILED], 0, error->message);
	}
}

static gboolean
on_save_timeout(
	gpointer data
){
	LatticeSmartFolders *self = data;
	g_autofree gchar *json = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonNode *root;

	self->save_id = 0;
	if (self->client == NULL || self->newer)
	{
		self->dirty = FALSE;
		return G_SOURCE_REMOVE;
	}
	json = lattice_smart_folders_to_json(self);
	if (strlen(json) > LATTICE_SMART_FOLDERS_JSON_MAX)
	{
		g_signal_emit(self, signals[SIGNAL_SAVE_FAILED], 0,
		              "the smart folders are too large to store with the account; shorten or remove some");
		return G_SOURCE_REMOVE;
	}
	parser = json_parser_new();
	if (!json_parser_load_from_data(parser, json, -1, NULL) || (root = json_parser_get_root(parser)) == NULL ||
	    !JSON_NODE_HOLDS_OBJECT(root))
		return G_SOURCE_REMOVE;
	self->dirty = FALSE;
	g_free(self->last_written);
	self->last_written = g_steal_pointer(&json);
	matrix_client_set_account_data_async(self->client, LATTICE_SMART_FOLDERS_EVENT, json_node_get_object(root),
	                                     NULL, on_saved, g_object_ref(self));
	return G_SOURCE_REMOVE;
}

/* a store half a second after the last edit (memory only: just "dirty") */
static void
schedule_save(
	LatticeSmartFolders *self
){
	if (self->quiet > 0)
		return;
	self->dirty = TRUE;
	if (self->client == NULL)
		return;
	g_clear_handle_id(&self->save_id, g_source_remove);
	self->save_id = g_timeout_add(SAVE_DELAY_MS, on_save_timeout, self);
}

/* ── this device's seen times (the encrypted store, the I/O thread) ──── */

typedef struct
{
	MatrixStore *store;
	gchar       *json;      /* to write; NULL to read */
	guint        generation;
} SeenJob;

static void
seen_job_free(
	gpointer data
){
	SeenJob *job = data;

	g_clear_object(&job->store);
	g_free(job->json);
	g_free(job);
}

/* On lattice's I/O thread: a handle of our own on the account's store. */
static void
seen_in_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	SeenJob *job = task_data;
	g_autoptr(MatrixStore) handle = NULL;
	g_autoptr(GError) error = NULL;
	gchar *value;

	(void)source;
	(void)cancellable;
	handle = matrix_store_open_thread_handle(job->store, &error);
	if (handle == NULL)
	{
		/* a memory store (tests): nothing kept across starts */
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	if (job->json != NULL)
	{
		if (!matrix_store_set_value(handle, SEEN_KEY, job->json, &error))
			g_warning("could not keep when smart folders were seen: %s", error->message);
		g_task_return_pointer(task, NULL, NULL);
		return;
	}
	value = matrix_store_get_value(handle, SEEN_KEY, &error);
	g_task_return_pointer(task, value, g_free);
}

/*
 * fill_missing_seen:
 *
 * Folders this device has no seen time for (new here, or the store had
 * none) start with nothing new: seen now (attached_at for those that came
 * with the account), kept; then every folder is counted.
 */
static void
fill_missing_seen(
	LatticeSmartFolders *self,
	gint64               when
){
	gboolean missing = FALSE;
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);
		gint64 *time = g_hash_table_lookup(self->seen, folder->id);

		if (time != NULL)
			folder->seen = *time;
		else
		{
			if (folder->seen == 0)
				folder->seen = when;
			time = g_new(gint64, 1);
			*time = folder->seen;
			g_hash_table_replace(self->seen, g_strdup(folder->id), time);
			missing = TRUE;
		}
		enqueue(self, folder->id, FALSE);
	}
	if (missing)
		save_seen(self);
}

static void
on_seen_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeSmartFolders *self = LATTICE_SMART_FOLDERS(source);
	SeenJob *job = g_task_get_task_data(G_TASK(result));
	g_autofree gchar *json = g_task_propagate_pointer(G_TASK(result), NULL);
	g_autoptr(JsonNode) root = NULL;

	(void)user_data;
	if (job->generation != self->generation)
		return;
	self->seen_loaded = TRUE;
	/* untrusted only as far as a damaged store goes: ids and times checked */
	root = (json != NULL && strlen(json) <= LATTICE_SMART_FOLDERS_JSON_MAX) ? json_from_string(json, NULL) : NULL;
	if (root != NULL && JSON_NODE_HOLDS_OBJECT(root))
	{
		g_autoptr(GList) names = json_object_get_members(json_node_get_object(root));
		GList *l;

		for (l = names; l != NULL && g_hash_table_size(self->seen) < LATTICE_SMART_FOLDERS_MAX * 2; l = l->next)
		{
			JsonNode *value = json_object_get_member(json_node_get_object(root), l->data);
			gint64 *time;

			if (!valid_id(l->data) || !JSON_NODE_HOLDS_VALUE(value) ||
			    json_node_get_value_type(value) != G_TYPE_INT64 || json_node_get_int(value) <= 0)
				continue;
			time = g_new(gint64, 1);
			*time = json_node_get_int(value);
			g_hash_table_replace(self->seen, g_strdup(l->data), time);
		}
	}
	/* folders this device has not opened yet start with nothing new */
	fill_missing_seen(self, self->attached_at);
}

static void
load_seen(
	LatticeSmartFolders *self
){
	MatrixStore *store = self->client != NULL ? matrix_client_get_store(self->client) : NULL;
	g_autoptr(GTask) task = NULL;
	SeenJob *job;

	if (store == NULL)
	{
		self->seen_loaded = TRUE;
		fill_missing_seen(self, self->attached_at);
		return;
	}
	job = g_new0(SeenJob, 1);
	job->store = g_object_ref(store);
	job->generation = self->generation;
	task = g_task_new(self, NULL, on_seen_read, NULL);
	g_task_set_source_tag(task, load_seen);
	g_task_set_task_data(task, job, seen_job_free);
	lattice_io_run_in_thread(task, seen_in_thread);
}

static void
on_seen_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)source;
	(void)user_data;
	g_free(g_task_propagate_pointer(G_TASK(result), NULL));
}

/* this device's seen times to the store (only those of folders that exist) */
static void
save_seen(
	LatticeSmartFolders *self
){
	MatrixStore *store = self->client != NULL ? matrix_client_get_store(self->client) : NULL;
	g_autoptr(JsonBuilder) builder = NULL;
	g_autoptr(JsonNode) root = NULL;
	g_autoptr(GTask) task = NULL;
	SeenJob *job;
	guint n;
	guint i;

	if (store == NULL || !self->seen_loaded)
		return;
	builder = json_builder_new();
	json_builder_begin_object(builder);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);

		if (folder->seen <= 0)
			continue;
		json_builder_set_member_name(builder, folder->id);
		json_builder_add_int_value(builder, folder->seen);
	}
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	job = g_new0(SeenJob, 1);
	job->store = g_object_ref(store);
	job->json = json_to_string(root, FALSE);
	job->generation = self->generation;
	task = g_task_new(self, NULL, on_seen_written, NULL);
	g_task_set_source_tag(task, save_seen);
	g_task_set_task_data(task, job, seen_job_free);
	lattice_io_run_in_thread(task, seen_in_thread);
}

/* ── the room list's rows ────────────────────────────────────────────── */

static void
push_rows(
	LatticeSmartFolders *self
){
	g_autoptr(GPtrArray) rows = NULL;
	LatticeRoomListModel *rooms;
	guint n;
	guint i;

	if (self->app == NULL)
		return;
	rooms = lattice_app_get_rooms(self->app);
	if (rooms == NULL)
		return;
	rows = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_room_data_free);
	n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);
		g_autofree gchar *row_id = g_strconcat(LATTICE_SMART_FOLDER_ID_PREFIX, folder->id, NULL);
		LatticeRoomData *row = lattice_room_data_new(row_id, folder->name);

		lattice_room_data_set_counts(row, folder->unread, 0);
		/* the preview line shows the query */
		lattice_room_data_set_details(row, NULL, folder->query);
		g_ptr_array_add(rows, row);
	}
	lattice_room_list_model_set_smart_folders(rooms, rows);
}

/* ── running the queries ─────────────────────────────────────────────── */

/*
 * narrowed:
 *
 * @query restricted to what others sent after @since (real time,
 * microseconds), the restriction placed right after the source so the
 * index answers it: `messages | filter ts > timestamp("...") and mine ==
 * FALSE | the rest`.
 */
static gchar *
narrowed(
	const gchar *query,
	gint64       since
){
	g_autoptr(GDateTime) time = NULL;
	g_autofree gchar *iso = NULL;
	gsize split = split_source(query);

	time = g_date_time_new_from_unix_utc_usec(MAX(since, 0));
	iso = g_date_time_format(time, "%Y-%m-%dT%H:%M:%S.%fZ");
	return g_strdup_printf("%.*s | filter ts > timestamp(\"%s\") and mine == FALSE%s", (gint)split, query, iso,
	                       query + split);
}

typedef struct
{
	LatticeSmartFolders *self;    /* ref */
	gchar               *id;
	gboolean             watch;
	gint64               started; /* real time the watch's run began */
	gint64               since;   /* the watch's lower bound */
	guint                generation;
} RunData;

static void
run_data_free(
	RunData *data
){
	g_object_unref(data->self);
	g_free(data->id);
	g_free(data);
}

static void pump(LatticeSmartFolders *self);

static gboolean
content_locked(
	LatticeSmartFolders *self
){
	return self->app != NULL &&
	       lattice_account_manager_get_content_locked_internal(lattice_app_get_accounts(self->app));
}

static gboolean
config_bool(
	LatticeSmartFolders *self,
	const gchar         *key
){
	return self->app != NULL && lattice_config_get_boolean(lattice_app_get_config(self->app), key);
}

static const gchar *
own_user_id(
	LatticeSmartFolders *self
){
	LatticeAccount *account = self->app != NULL ? lattice_app_get_active_account(self->app) : NULL;

	return account != NULL ? lattice_account_get_user_id(account) : NULL;
}

/* a cell of @row in column @name, cleaned to one line, or NULL */
static gchar *
cell_line(
	LatticeQueryResult *result,
	guint               row,
	const gchar        *name,
	guint               max
){
	gint column = lattice_query_result_find_column(result, name);
	const gchar *text;

	if (column < 0 || lattice_query_result_is_null(result, row, (guint)column))
		return NULL;
	text = lattice_query_result_get_cell(result, row, (guint)column);
	if (text == NULL || *text == '\0')
		return NULL;
	return lattice_convert_clean_line(text, max);
}

/*
 * notify_matches:
 *
 * A watch's new rows: each event once, the first
 * LATTICE_SMART_FOLDER_WATCH_MAX_SHOWN as notifications of their own, the
 * rest summed up in one.  The title is the folder's name; the body says
 * who and where, and the text only with notifications.show_content.
 */
static void
notify_matches(
	LatticeSmartFolders *self,
	LatticeSmartFolder  *folder,
	LatticeQueryResult  *result
){
	LatticeNotifier *notifier;
	gboolean sound;
	gboolean show_content;
	const gchar *last_room = NULL;
	guint shown = 0;
	guint more = 0;
	guint n;
	guint r;

	notifier = self->app != NULL ? lattice_account_manager_get_notifier(lattice_app_get_accounts(self->app)) : NULL;
	sound = !folder->quiet && config_bool(self, "notifications.sound");
	show_content = config_bool(self, "notifications.show_content");
	n = lattice_query_result_get_n_rows(result);
	for (r = 0; r < n; r++)
	{
		const gchar *event_id = lattice_query_result_get_row_event_id(result, r);
		const gchar *room_id = lattice_query_result_get_row_room_id(result, r);
		g_autoptr(LatticeNotification) notification = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *sender = NULL;
		g_autofree gchar *room = NULL;
		g_autofree gchar *text = NULL;
		g_autofree gchar *body = NULL;

		/* a row that is no message cannot be told apart, nor opened */
		if (event_id == NULL || room_id == NULL || g_hash_table_contains(folder->notified, event_id))
			continue;
		if (g_hash_table_size(folder->notified) >= NOTIFIED_MAX)
			g_hash_table_remove_all(folder->notified);
		g_hash_table_add(folder->notified, g_strdup(event_id));
		last_room = room_id;
		if (shown >= LATTICE_SMART_FOLDER_WATCH_MAX_SHOWN)
		{
			more++;
			continue;
		}
		shown++;
		if (notifier == NULL)
			continue;
		sender = cell_line(result, r, "sender_name", 64);
		room = cell_line(result, r, "room", 64);
		if (show_content)
			text = cell_line(result, r, "body", 200);
		if (sender != NULL && room != NULL)
			body = g_strdup_printf("%s in %s%s%s", sender, room, text != NULL ? ": " : "", text != NULL ? text : "");
		else
			body = g_strdup(text != NULL ? text : "New match");
		notification = lattice_notification_new(own_user_id(self), room_id, event_id, folder->name, body,
		                                         LATTICE_NOTIFICATION_REASON_WATCH);
		lattice_notification_set_sound(notification, sound);
		if (!lattice_notifier_show(notifier, notification, &error))
			g_debug("smart folder: notification not shown: %s", error->message);
	}
	if (more > 0 && notifier != NULL)
	{
		g_autoptr(LatticeNotification) notification = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *body = g_strdup_printf("and %u more", more);

		notification = lattice_notification_new(own_user_id(self), last_room, NULL, folder->name, body,
		                                         LATTICE_NOTIFICATION_REASON_WATCH);
		lattice_notification_set_sound(notification, FALSE);
		if (!lattice_notifier_show(notifier, notification, &error))
			g_debug("smart folder: notification not shown: %s", error->message);
	}
}

static void
on_count_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	RunData *data = user_data;
	LatticeSmartFolders *self = data->self;
	g_autoptr(LatticeQueryResult) answer = NULL;
	g_autoptr(GError) error = NULL;
	LatticeSmartFolder *folder;

	answer = lattice_query_engine_run_in_room_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	folder = data->generation == self->generation ? lattice_smart_folders_lookup(self, data->id) : NULL;
	if (answer == NULL)
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_debug("smart folder %s: %s", data->id, error->message);
	}
	else if (folder != NULL && !data->watch)
	{
		guint unread = lattice_query_result_get_n_rows(answer);

		if (unread != folder->unread)
		{
			folder->unread = unread;
			push_rows(self);
			g_signal_emit(self, signals[SIGNAL_UNREAD_CHANGED], 0, folder->id);
		}
	}
	else if (folder != NULL && folder->watch && !content_locked(self))
	{
		/* the next check starts where this one did */
		folder->checked = data->started;
		if (config_bool(self, "notifications.enabled"))
			notify_matches(self, folder, answer);
	}
	self->busy = FALSE;
	if (!g_cancellable_is_cancelled(self->cancellable))
		pump(self);
	run_data_free(data);
}

/* the next job, if none runs: one query at a time */
static void
pump(
	LatticeSmartFolders *self
){
	while (!self->busy && self->app != NULL && !g_queue_is_empty(self->jobs))
	{
		Job *job = g_queue_pop_head(self->jobs);
		LatticeSmartFolder *folder = lattice_smart_folders_lookup(self, job->id);
		g_autofree gchar *query = NULL;
		RunData *data;

		/* nothing about messages is looked at behind the app lock */
		if (folder == NULL || content_locked(self) || (job->watch && !folder->watch) ||
		    (!job->watch && folder->seen == 0))
		{
			job_free(job);
			continue;
		}
		data = g_new0(RunData, 1);
		data->self = g_object_ref(self);
		data->id = g_strdup(folder->id);
		data->watch = job->watch;
		data->generation = self->generation;
		data->started = g_get_real_time();
		if (job->watch)
		{
			gint64 from = folder->checked > 0 ? folder->checked - WATCH_OVERLAP_USEC : self->attached_at;

			data->since = MAX(from, self->attached_at);
			query = narrowed(folder->query, data->since);
		}
		else
			query = narrowed(folder->query, folder->seen);
		job_free(job);
		self->busy = TRUE;
		lattice_query_engine_run_in_room_async(lattice_app_get_query_engine(self->app), query, NULL, self->cancellable,
		                                       on_count_done, data);
	}
}

/* @id's count (and, with @watch, its watch) to run; no duplicates */
static void
enqueue(
	LatticeSmartFolders *self,
	const gchar         *id,
	gboolean             watch
){
	GList *l;
	Job *job;

	for (l = self->jobs->head; l != NULL; l = l->next)
	{
		Job *queued = l->data;

		if (strcmp(queued->id, id) == 0 && queued->watch == watch)
			return;
	}
	job = g_new0(Job, 1);
	job->id = g_strdup(id);
	job->watch = watch;
	g_queue_push_tail(self->jobs, job);
	pump(self);
}

/* every folder's count, and every watch */
static void
run_all(
	LatticeSmartFolders *self,
	gboolean             watches
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->folders));
	guint i;

	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) folder = g_list_model_get_item(G_LIST_MODEL(self->folders), i);

		enqueue(self, folder->id, FALSE);
		if (watches && folder->watch)
			enqueue(self, folder->id, TRUE);
	}
}

static gboolean
on_tick(
	gpointer user_data
){
	LatticeSmartFolders *self = user_data;

	self->tick_id = 0;
	self->last_pass = g_get_monotonic_time();
	run_all(self, TRUE);
	return G_SOURCE_REMOVE;
}

/*
 * on_batch_indexed:
 *
 * A sync batch reached the index: the folders run again, at most once
 * per interval (a quieter batch waits for the rest of it).
 */
static void
on_batch_indexed(
	GObject  *bridge,
	gpointer  user_data
){
	LatticeSmartFolders *self = user_data;
	gint64 wait;

	(void)bridge;
	if (self->tick_id != 0 || g_list_model_get_n_items(G_LIST_MODEL(self->folders)) == 0)
		return;
	wait = self->last_pass + (gint64)self->interval * G_USEC_PER_SEC - g_get_monotonic_time();
	if (self->last_pass == 0 || wait <= 0)
		self->tick_id = g_idle_add(on_tick, self);
	else
		self->tick_id = g_timeout_add((guint)(wait / 1000) + 1, on_tick, self);
}


static void
on_run_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	LatticeQueryResult *answer;

	answer = lattice_query_engine_run_in_room_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (answer == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, answer, g_object_unref);
}

/**
 * lattice_smart_folders_run_async:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 * @cancellable: (nullable): a #GCancellable
 * @callback: called with the result; finish with
 *   lattice_smart_folders_run_finish()
 * @user_data: data for @callback
 *
 * Runs a folder's query (all of it, not only what is new) on the query
 * engine's thread, as the query pane does
 * (lattice_query_engine_run_in_room_async()).  A folder that does not
 * exist is %LATTICE_ERROR_NOT_FOUND.  Opening a folder also marks it
 * seen: lattice_smart_folders_mark_seen().
 *
 * |[<!-- language="C" -->
 * static void
 * on_rows(GObject *source, GAsyncResult *result, gpointer user_data)
 * {
 *     g_autoptr(GError) error = NULL;
 *     g_autoptr(LatticeQueryResult) rows =
 *         lattice_smart_folders_run_finish(LATTICE_SMART_FOLDERS(source), result, &error);
 *     ...
 * }
 *
 * lattice_smart_folders_run_async(folders, "photos", NULL, on_rows, NULL);
 * ]|
 */
void
lattice_smart_folders_run_async(
	LatticeSmartFolders *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LatticeSmartFolder *folder;

	g_return_if_fail(LATTICE_IS_SMART_FOLDERS(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_smart_folders_run_async);
	folder = lattice_smart_folders_lookup(self, id);
	if (folder == NULL || self->app == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no such smart folder");
		return;
	}
	lattice_query_engine_run_in_room_async(lattice_app_get_query_engine(self->app), folder->query, NULL, cancellable,
	                                       on_run_done, g_steal_pointer(&task));
}

/**
 * lattice_smart_folders_run_finish:
 * @self: a #LatticeSmartFolders
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the folder's rows
 */
LatticeQueryResult *
lattice_smart_folders_run_finish(
	LatticeSmartFolders  *self,
	GAsyncResult         *result,
	GError              **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_smart_folders_mark_seen:
 * @self: a #LatticeSmartFolders
 * @id: a folder's id
 *
 * The user looked at the folder: nothing in it is new any more (its
 * unread count drops to 0).  The time is kept for this device only.
 *
 * |[<!-- language="C" -->
 * lattice_smart_folders_mark_seen(folders, lattice_room_list_item_get_smart_folder_id(item));
 * ]|
 */
void
lattice_smart_folders_mark_seen(
	LatticeSmartFolders *self,
	const gchar         *id
){
	LatticeSmartFolder *folder;
	gint64 *time;

	g_return_if_fail(LATTICE_IS_SMART_FOLDERS(self));
	folder = lattice_smart_folders_lookup(self, id);
	if (folder == NULL)
		return;
	folder->seen = g_get_real_time();
	time = g_new(gint64, 1);
	*time = folder->seen;
	g_hash_table_replace(self->seen, g_strdup(folder->id), time);
	save_seen(self);
	if (folder->unread != 0)
	{
		folder->unread = 0;
		push_rows(self);
		g_signal_emit(self, signals[SIGNAL_UNREAD_CHANGED], 0, folder->id);
	}
}

/**
 * lattice_smart_folders_refresh:
 * @self: a #LatticeSmartFolders
 *
 * Counts every folder's new matches again and runs every watch now,
 * whatever the interval (syncs do it by themselves).
 */
void
lattice_smart_folders_refresh(
	LatticeSmartFolders *self
){
	g_return_if_fail(LATTICE_IS_SMART_FOLDERS(self));
	run_all(self, TRUE);
}

/**
 * lattice_smart_folders_get_busy:
 * @self: a #LatticeSmartFolders
 *
 * Returns: whether a count or a watch is running or waiting to
 */
gboolean
lattice_smart_folders_get_busy(
	LatticeSmartFolders *self
){
	g_return_val_if_fail(LATTICE_IS_SMART_FOLDERS(self), FALSE);
	return self->busy || !g_queue_is_empty(self->jobs) || self->tick_id != 0;
}

/**
 * lattice_smart_folders_set_watch_interval:
 * @self: a #LatticeSmartFolders
 * @seconds: the least time between two runs after syncs (0: after every
 *   sync; tests use it)
 *
 * The default is %LATTICE_SMART_FOLDER_WATCH_INTERVAL.
 */
void
lattice_smart_folders_set_watch_interval(
	LatticeSmartFolders *self,
	guint                seconds
){
	g_return_if_fail(LATTICE_IS_SMART_FOLDERS(self));
	self->interval = seconds;
}

/* ── the account ─────────────────────────────────────────────────────── */

/* the stored folders, as JSON text, or NULL when none are stored */
static gchar *
stored_folders(
	LatticeSmartFolders *self
){
	JsonObject *content = self->client != NULL
	                      ? matrix_client_get_account_data(self->client, LATTICE_SMART_FOLDERS_EVENT) : NULL;
	g_autoptr(JsonNode) node = NULL;

	if (content == NULL)
		return NULL;
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, content);
	return json_to_string(node, FALSE);
}

/* the stored folders read again (skipping our own write echoed back) */
static void
reload_from_account(
	LatticeSmartFolders *self
){
	g_autofree gchar *json = stored_folders(self);
	g_autoptr(GError) error = NULL;

	if (json == NULL)
		return;
	if (self->last_written != NULL)
	{
		g_autoptr(JsonParser) ours = json_parser_new();
		g_autoptr(JsonParser) theirs = json_parser_new();

		/* compared as JSON values: a server may reorder members */
		if (json_parser_load_from_data(ours, self->last_written, -1, NULL) &&
		    json_parser_load_from_data(theirs, json, -1, NULL) &&
		    json_node_equal(json_parser_get_root(ours), json_parser_get_root(theirs)))
			return;
	}
	/* an edit of ours still waiting: ours is written over it */
	if (self->dirty && self->save_id != 0)
		return;
	if (!lattice_smart_folders_load_json(self, json, &error))
		g_warning("the stored smart folders were not read: %s", error->message);
}

static void
on_account_data_changed(
	MatrixClient *client,
	const gchar  *event_type,
	gpointer      user_data
){
	(void)client;
	if (g_strcmp0(event_type, LATTICE_SMART_FOLDERS_EVENT) == 0)
		reload_from_account(user_data);
}

/*
 * attach_account:
 *
 * Follows the app's active account: its stored folders, written back on
 * edits, its sync batches for the watches, its store for the seen
 * times.  The demo and no account: in memory.
 */
static void
attach_account(
	LatticeSmartFolders *self
){
	LatticeAccount *account = NULL;
	MatrixClient *client = NULL;
	GObject *bridge = NULL;

	if (self->app != NULL && lattice_app_get_demo_source_internal(self->app) == NULL)
		account = lattice_app_get_active_account(self->app);
	if (account != NULL)
	{
		client = lattice_account_get_client_internal(account);
		bridge = (GObject *)lattice_account_get_bridge_internal(account);
	}
	if (bridge != self->bridge)
	{
		if (self->bridge != NULL)
			g_clear_signal_handler(&self->batch_id, self->bridge);
		g_clear_object(&self->bridge);
		if (bridge != NULL)
		{
			self->bridge = g_object_ref(bridge);
			self->batch_id = g_signal_connect(bridge, "batch-indexed", G_CALLBACK(on_batch_indexed), self);
		}
	}
	if (client == self->client)
	{
		push_rows(self);
		return;
	}
	if (self->client != NULL)
	{
		/* an edit still waiting goes to the account it was made on */
		if (self->save_id != 0)
		{
			g_source_remove(self->save_id);
			on_save_timeout(self);
		}
		g_clear_signal_handler(&self->account_data_id, self->client);
		g_clear_object(&self->client);
	}
	/* a new account: nothing of the old one's carries over */
	g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->cancellable);
	self->cancellable = g_cancellable_new();
	g_queue_clear_full(self->jobs, job_free);
	self->busy = FALSE;
	self->generation++;
	self->attached_at = g_get_real_time();
	self->last_pass = 0;
	g_clear_pointer(&self->last_written, g_free);
	g_hash_table_remove_all(self->seen);
	self->seen_loaded = FALSE;
	self->newer = FALSE;
	self->dirty = FALSE;
	self->quiet++;
	g_list_store_remove_all(self->folders);
	self->quiet--;
	if (client != NULL)
	{
		self->client = g_object_ref(client);
		self->account_data_id = g_signal_connect(client, "account-data-changed",
		                                         G_CALLBACK(on_account_data_changed), self);
	}
	reload_from_account(self);
	self->dirty = FALSE;
	emit_changed(self);
	load_seen(self);
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	attach_account(user_data);
}

static void
on_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	attach_account(user_data);
}

/* the app lock opened: what waited behind it is counted */
static void
on_locked_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeSmartFolders *self = user_data;

	(void)object;
	(void)pspec;
	if (!content_locked(self))
		run_all(self, FALSE);
}

/**
 * lattice_app_get_smart_folders:
 * @self: a #LatticeApp
 *
 * The user's smart folders, made on first use.  They follow the active
 * account (stored with it as account data %LATTICE_SMART_FOLDERS_EVENT,
 * on every device; when each was last opened is this device's own) and
 * keep their rows in lattice_app_get_rooms(); the demo's are in memory.
 *
 * |[<!-- language="C" -->
 * LatticeSmartFolders *folders = lattice_app_get_smart_folders(app);
 * GListModel *list = lattice_smart_folders_get_folders(folders);
 * ]|
 *
 * Returns: (transfer none): the folders
 */
LatticeSmartFolders *
lattice_app_get_smart_folders(
	LatticeApp *self
){
	LatticeSmartFolders *folders;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	folders = g_object_get_data(G_OBJECT(self), "lattice-smart-folders");
	if (folders != NULL)
		return folders;
	folders = g_object_new(LATTICE_TYPE_SMART_FOLDERS, NULL);
	folders->app = self;
	g_object_add_weak_pointer(G_OBJECT(self), (gpointer *)&folders->app);
	folders->active_account_id = g_signal_connect(self, "notify::active-account", G_CALLBACK(on_active_account),
	                                              folders);
	folders->rooms_changed_id = g_signal_connect(self, "rooms-changed", G_CALLBACK(on_rooms_changed), folders);
	if (lattice_app_get_app_lock(self) != NULL)
		g_signal_connect_object(lattice_app_get_app_lock(self), "notify::locked", G_CALLBACK(on_locked_changed),
		                        folders, 0);
	g_object_set_data_full(G_OBJECT(self), "lattice-smart-folders", folders, g_object_unref);
	attach_account(folders);
	return folders;
}
