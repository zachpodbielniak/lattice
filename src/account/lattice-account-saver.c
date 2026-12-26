/* lattice-account-saver.c - a document of lattice's, kept with an account
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * See lattice-account-saver-private.h.
 */

#include "account/lattice-account-saver-private.h"

#include <string.h>

/* after the last edit */
#define SAVE_DELAY_MS   (500)
/* after the first edit, for the copy on this computer */
#define KEEP_DELAY_MS   (100)
/* after a failure, doubled each time */
#define RETRY_FIRST_MS  (2 * 1000)
#define RETRY_MOST_MS   (10 * 60 * 1000)
/* a sync that came tries again sooner, but not at every one */
#define RETRY_SYNC_US   (15 * G_USEC_PER_SEC)
/* no sync said whether another device stored something: long enough */
#define HELD_WAIT_S    (30)
/* writes of ours whose echo has not come: more are not remembered */
#define MAX_ECHOES      (16)
#define DROPPED         "%s changed on another device: an edit made here that was never sent is dropped"
/* where an unsent document waits in the account's store: this and its type */
#define UNSAVED_KEY     "lattice.unsaved."

struct _LatticeAccountSaver
{
	GObject                         parent_instance;

	LatticeAccountData             *data;
	gulong                          changed_id;
	gulong                          synced_id;
	gulong                          flush_id;
	gchar                          *type;
	gchar                          *what;
	gchar                          *key;
	gsize                           max;
	const LatticeAccountSaverFuncs *funcs;
	gpointer                        owner;        /* NULL once closed */

	gboolean                        unsaved;      /* an edit the server does not have */
	guint                           timer;        /* the next write */
	guint                           keep_id;      /* the next copy on this computer */
	gchar                          *writing;      /* on its way */
	guint                           seen;         /* how often it came back meanwhile */
	gchar                          *next;         /* closed: the last one, once that ended */
	gboolean                        kept;         /* there is a copy on this computer */
	GPtrArray                      *bases;        /* what the server may have under our edits; "" for nothing */
	GPtrArray                      *echoes;       /* our writes, oldest first; the last is what is shown */

	gboolean                        failing;      /* and the owner was told */
	gboolean                        unreachable;  /* no answer: worth trying when there is one */
	guint                           retry_ms;
	gint64                          failed_at;    /* monotonic */

	gboolean                        synced;       /* a sync came since */
	gboolean                        held;         /* an earlier run's edit is shown, and sent after a sync */
	guint                           held_id;      /* or without one */
};

G_DEFINE_FINAL_TYPE(LatticeAccountSaver, lattice_account_saver, G_TYPE_OBJECT)

static void send(LatticeAccountSaver *self, const gchar *json);

static void
lattice_account_saver_dispose(
	GObject *object
){
	LatticeAccountSaver *self = LATTICE_ACCOUNT_SAVER(object);

	g_clear_handle_id(&self->timer, g_source_remove);
	g_clear_handle_id(&self->keep_id, g_source_remove);
	g_clear_handle_id(&self->held_id, g_source_remove);
	if (self->data != NULL)
	{
		g_clear_signal_handler(&self->changed_id, self->data);
		g_clear_signal_handler(&self->synced_id, self->data);
		g_clear_signal_handler(&self->flush_id, self->data);
	}
	g_clear_object(&self->data);
	G_OBJECT_CLASS(lattice_account_saver_parent_class)->dispose(object);
}

static void
lattice_account_saver_finalize(
	GObject *object
){
	LatticeAccountSaver *self = LATTICE_ACCOUNT_SAVER(object);

	g_free(self->type);
	g_free(self->what);
	g_free(self->key);
	g_free(self->writing);
	g_free(self->next);
	g_ptr_array_unref(self->bases);
	g_ptr_array_unref(self->echoes);
	G_OBJECT_CLASS(lattice_account_saver_parent_class)->finalize(object);
}

static void
lattice_account_saver_class_init(
	LatticeAccountSaverClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_account_saver_dispose;
	G_OBJECT_CLASS(klass)->finalize = lattice_account_saver_finalize;
}

static void
lattice_account_saver_init(
	LatticeAccountSaver *self
){
	self->bases = g_ptr_array_new_with_free_func(g_free);
	self->echoes = g_ptr_array_new_with_free_func(g_free);
	self->retry_ms = RETRY_FIRST_MS;
}

/* Two documents, "" for none, compared as JSON values, not text: a server
 * (or a store) may give the members back in another order. */
static gboolean
same(
	const gchar *a,
	const gchar *b
){
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;

	if (strcmp(a, b) == 0)
		return TRUE;
	first = json_from_string(a, NULL);
	second = json_from_string(b, NULL);
	return first != NULL && second != NULL && json_node_equal(first, second);
}

/* The format a document says it has. */
static gint64
format_of(
	const gchar *json
){
	g_autoptr(JsonNode) root = json_from_string(json, NULL);
	JsonNode *version;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return 0;
	version = json_object_get_member(json_node_get_object(root), "version");
	return version != NULL && JSON_NODE_HOLDS_VALUE(version) ? json_node_get_int(version) : 0;
}

/* Where @json is among @list, the newest first; -1: nowhere. */
static gint
find(
	GPtrArray   *list,
	const gchar *json
){
	gint i;

	for (i = (gint)list->len - 1; i >= 0; i--)
		if (same(list->pdata[i], json))
			return i;
	return -1;
}

gchar *
lattice_account_saver_dup_stored(
	LatticeAccountSaver *self
){
	JsonObject *content = lattice_account_data_get(self->data, self->type);
	g_autoptr(JsonNode) node = NULL;

	if (content == NULL)
		return NULL;
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, content);
	return json_to_string(node, FALSE);
}

static void
add_base(
	LatticeAccountSaver *self,
	const gchar         *json
){
	const gchar *text = json != NULL ? json : "";

	if (find(self->bases, text) < 0)
		g_ptr_array_add(self->bases, g_strdup(text));
}

/* ── the copy on this computer ───────────────────────────────────────── */

static void
on_kept(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)user_data;
	if (!lattice_account_data_finish(LATTICE_ACCOUNT_DATA(source), result, &error))
		g_debug("account saver: %s", error->message);
}

/* @json, unsent, and what it was made from: for the next start */
static void
keep(
	LatticeAccountSaver *self,
	const gchar         *json
){
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonObject *object = json_object_new();
	JsonArray *bases = json_array_new();
	g_autofree gchar *text = NULL;
	guint i;

	for (i = 0; i < self->bases->len; i++)
		json_array_add_string_element(bases, self->bases->pdata[i]);
	json_object_set_array_member(object, "bases", bases);
	json_object_set_string_member(object, "content", json);
	json_node_take_object(node, object);
	text = json_to_string(node, FALSE);
	self->kept = TRUE;
	lattice_account_data_write_async(self->data, self->key, text, NULL, on_kept, NULL);
}

/* The server has everything: nothing is waiting any more. */
static void
all_saved(
	LatticeAccountSaver *self
){
	self->unsaved = FALSE;
	self->held = FALSE;
	g_clear_handle_id(&self->held_id, g_source_remove);
	g_ptr_array_set_size(self->bases, 0);
	g_clear_handle_id(&self->keep_id, g_source_remove);
	if (self->kept)
		lattice_account_data_write_async(self->data, self->key, "", NULL, on_kept, NULL);
	self->kept = FALSE;
}

static gboolean
on_keep(
	gpointer data
){
	LatticeAccountSaver *self = data;
	g_autofree gchar *json = NULL;

	self->keep_id = 0;
	json = self->owner != NULL && self->unsaved ? self->funcs->dup_content(self->owner) : NULL;
	if (json != NULL && strlen(json) <= self->max)
		keep(self, json);
	return G_SOURCE_REMOVE;
}

/* lattice quits before the copy's time: an edit of the last moment stays */
static void
on_flush(
	LatticeAccountData *data,
	gpointer            user_data
){
	LatticeAccountSaver *self = user_data;

	(void)data;
	if (self->keep_id == 0)
		return;
	g_clear_handle_id(&self->keep_id, g_source_remove);
	(void)on_keep(self);
}

/* ── writing ─────────────────────────────────────────────────────────── */

static void
tell_failed(
	LatticeAccountSaver *self,
	const gchar         *message
){
	/* once until it works, not at every try; and an owner that let go
	 * left a copy for the next start */
	if (self->failing || self->owner == NULL)
	{
		g_debug("still could not store %s: %s", self->what, message);
		return;
	}
	g_warning("could not store %s: %s", self->what, message);
	self->funcs->failed(self->owner, message);
	self->failing = TRUE;
}

/* The document as it is now goes out; one that is on its way ends first
 * (on_written() comes back here). */
static gboolean
on_save(
	gpointer data
){
	LatticeAccountSaver *self = data;
	g_autofree gchar *json = NULL;

	self->timer = 0;
	if (self->writing != NULL || self->owner == NULL || self->held)
		return G_SOURCE_REMOVE;
	json = self->funcs->dup_content(self->owner);
	if (json == NULL)
		all_saved(self);   /* a newer lattice's: never written over */
	else if (strlen(json) > self->max)
	{
		g_autofree gchar *why = g_strdup_printf("%s are too large to store with the account; remove or shorten some",
		                                        self->what);

		/* not tried again before the next edit */
		tell_failed(self, why);
	}
	else
		send(self, json);
	return G_SOURCE_REMOVE;
}

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccountSaver) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *written = g_steal_pointer(&self->writing);
	g_autofree gchar *next = g_steal_pointer(&self->next);

	if (!lattice_account_data_finish(LATTICE_ACCOUNT_DATA(source), result, &error))
	{
		/* the edit is still unsaved.  Its echo stays expected: it may
		 * have been the answer that got lost */
		self->failed_at = g_get_monotonic_time();
		self->unreachable = error->domain != MATRIX_SERVER_ERROR;
		tell_failed(self, error->message);
		if (self->owner != NULL && self->timer == 0)
			self->timer = g_timeout_add(self->retry_ms, on_save, self);
		self->retry_ms = MIN(self->retry_ms * 2, RETRY_MOST_MS);
		return;
	}
	self->failing = FALSE;
	self->unreachable = FALSE;
	self->retry_ms = RETRY_FIRST_MS;
	/* the write itself is one; more: the sync was faster than the answer,
	 * and no echo of this one (or an older one) is still to come */
	if (self->seen > 1 && self->echoes->len > 1)
		g_ptr_array_remove_range(self->echoes, 0, self->echoes->len - 1);
	if (next != NULL)
		send(self, next);
	else if (self->owner != NULL)
	{
		/* edited while it was on its way: the timer has it, or it does now */
		g_autofree gchar *now = self->funcs->dup_content(self->owner);

		if (now == NULL || same(now, written))
		{
			g_clear_handle_id(&self->timer, g_source_remove);
			all_saved(self);
		}
		else if (self->timer == 0)
			self->timer = g_timeout_add(SAVE_DELAY_MS, on_save, self);
	}
	else
		all_saved(self);
}

static void
send(
	LatticeAccountSaver *self,
	const gchar         *json
){
	g_autoptr(JsonNode) root = json_from_string(json, NULL);

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return;
	self->writing = g_strdup(json);
	self->seen = 0;
	add_base(self, json);   /* the answer may be what gets lost */
	/* once, when it is tried again */
	if (self->echoes->len == 0 || !same(self->echoes->pdata[self->echoes->len - 1], json))
	{
		if (self->echoes->len >= MAX_ECHOES)
			g_ptr_array_remove_index(self->echoes, 0);
		g_ptr_array_add(self->echoes, g_strdup(json));
	}
	lattice_account_data_set_async(self->data, self->type, json_node_get_object(root), NULL, on_written,
	                               g_object_ref(self));
}

void
lattice_account_saver_edited(
	LatticeAccountSaver *self
){
	if (!self->unsaved)
	{
		g_autofree gchar *stored = lattice_account_saver_dup_stored(self);

		add_base(self, stored);
	}
	self->unsaved = TRUE;
	/* an edit made now goes out whatever another device wrote */
	self->held = FALSE;
	g_clear_handle_id(&self->held_id, g_source_remove);
	g_clear_handle_id(&self->timer, g_source_remove);
	self->timer = g_timeout_add(SAVE_DELAY_MS, on_save, self);
	if (self->keep_id == 0)
		self->keep_id = g_timeout_add(KEEP_DELAY_MS, on_keep, self);
}

gboolean
lattice_account_saver_get_unsaved(
	LatticeAccountSaver *self
){
	return self->unsaved;
}

void
lattice_account_saver_close(
	LatticeAccountSaver *self
){
	g_autofree gchar *json = self->unsaved ? self->funcs->dup_content(self->owner) : NULL;

	self->owner = NULL;
	g_clear_handle_id(&self->timer, g_source_remove);
	g_clear_handle_id(&self->keep_id, g_source_remove);
	g_clear_handle_id(&self->held_id, g_source_remove);
	g_clear_signal_handler(&self->changed_id, self->data);
	g_clear_signal_handler(&self->synced_id, self->data);
	g_clear_signal_handler(&self->flush_id, self->data);
	if (json == NULL || strlen(json) > self->max)
		return;
	keep(self, json);
	if (self->writing == NULL)
		send(self, json);
	else if (!same(self->writing, json))
		self->next = g_steal_pointer(&json);
}

/* ── reading ─────────────────────────────────────────────────────────── */

/* An earlier run's edit goes out: the server still has what it was made
 * from, as far as can be known. */
static void
release_held(
	LatticeAccountSaver *self
){
	if (!self->held)
		return;
	self->held = FALSE;
	g_clear_handle_id(&self->held_id, g_source_remove);
	on_save(self);
}

/* No sync came: offline, or a daemon older than 0.62.0 without an index. */
static gboolean
on_held_wait(
	gpointer data
){
	LatticeAccountSaver *self = data;

	self->held_id = 0;
	release_held(self);
	return G_SOURCE_REMOVE;
}

/*
 * on_found:
 *
 * What an earlier run could not store, if anything: it is shown when the
 * server still had what it was made from, and sent once a sync said that
 * no other device wrote meanwhile (on_changed() drops it if one did).
 */
static void
on_found(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeAccountSaver) self = user_data;
	g_autofree gchar *text = lattice_account_data_read_finish(LATTICE_ACCOUNT_DATA(source), result, NULL);
	g_autoptr(JsonNode) root = text != NULL ? json_from_string(text, NULL) : NULL;
	JsonObject *object = root != NULL && JSON_NODE_HOLDS_OBJECT(root) ? json_node_get_object(root) : NULL;
	g_autofree gchar *stored = NULL;
	const gchar *content;
	JsonArray *bases;
	guint i;

	if (object == NULL || self->owner == NULL || self->unsaved ||
	    !json_object_has_member(object, "bases") || !json_object_has_member(object, "content") ||
	    !JSON_NODE_HOLDS_ARRAY(json_object_get_member(object, "bases")))
		return;
	content = json_object_get_string_member_with_default(object, "content", NULL);
	if (content == NULL)
		return;
	self->kept = TRUE;
	bases = json_object_get_array_member(object, "bases");
	for (i = 0; i < json_array_get_length(bases); i++)
		add_base(self, json_array_get_string_element(bases, i));
	stored = lattice_account_saver_dup_stored(self);
	if (stored != NULL && (same(stored, content) || find(self->bases, stored) < 0))
	{
		if (!same(stored, content))
			g_message(DROPPED, self->what);
		all_saved(self);
		return;
	}
	self->unsaved = TRUE;
	self->held = TRUE;
	self->held_id = g_timeout_add_seconds(HELD_WAIT_S, on_held_wait, self);
	self->funcs->load(self->owner, content);
	if (self->synced)
		release_held(self);
}

static void
on_changed(
	LatticeAccountData *data,
	const gchar        *type,
	gpointer            user_data
){
	LatticeAccountSaver *self = user_data;
	g_autofree gchar *json = NULL;
	gint at;

	(void)data;
	if (g_strcmp0(type, self->type) != 0)
		return;
	json = lattice_account_saver_dup_stored(self);
	if (json == NULL)
		return;
	if (self->writing != NULL && same(self->writing, json))
		self->seen++;
	if (self->unsaved)
	{
		g_autofree gchar *mine = self->funcs->dup_content(self->owner);

		if (self->held)
		{
			/* an earlier run's: it did arrive, or another device
			 * wrote after it */
			if (mine != NULL && same(json, mine))
			{
				all_saved(self);
				return;
			}
			if (find(self->bases, json) >= 0)
				return;
			g_message(DROPPED, self->what);
		}
		/* ours is written over it (the last writer wins), but never
		 * over what a newer lattice wrote */
		else if (mine != NULL && format_of(json) <= format_of(mine))
			return;
		g_clear_handle_id(&self->timer, g_source_remove);
		all_saved(self);
	}
	at = find(self->echoes, json);
	if (at >= 0)
	{
		/* our own; an older one is followed by the newer ones */
		if (at > 0)
			g_ptr_array_remove_range(self->echoes, 0, (guint)at);
		return;
	}
	g_ptr_array_set_size(self->echoes, 0);
	self->funcs->load(self->owner, json);
}

/* A sync came: the server can be reached again. */
static void
on_synced(
	LatticeAccountData *data,
	gpointer            user_data
){
	LatticeAccountSaver *self = user_data;

	(void)data;
	self->synced = TRUE;
	release_held(self);
	if (!self->unreachable || !self->unsaved || self->writing != NULL ||
	    g_get_monotonic_time() - self->failed_at < RETRY_SYNC_US)
		return;
	self->unreachable = FALSE;
	g_clear_handle_id(&self->timer, g_source_remove);
	on_save(self);
}

LatticeAccountSaver *
lattice_account_saver_new(
	LatticeAccountData             *data,
	const gchar                    *type,
	const gchar                    *what,
	gsize                           max,
	const LatticeAccountSaverFuncs *funcs,
	gpointer                        owner
){
	LatticeAccountSaver *self = g_object_new(LATTICE_TYPE_ACCOUNT_SAVER, NULL);

	self->data = g_object_ref(data);
	self->type = g_strdup(type);
	self->what = g_strdup(what);
	self->key = g_strconcat(UNSAVED_KEY, type, NULL);
	self->max = max;
	self->funcs = funcs;
	self->owner = owner;
	self->changed_id = g_signal_connect(data, "changed", G_CALLBACK(on_changed), self);
	self->synced_id = g_signal_connect(data, "synced", G_CALLBACK(on_synced), self);
	self->flush_id = g_signal_connect(data, "flush", G_CALLBACK(on_flush), self);
	lattice_account_data_read_async(data, self->key, NULL, on_found, g_object_ref(self));
	return self;
}
