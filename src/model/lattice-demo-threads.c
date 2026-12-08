/* lattice-demo-threads.c - the offline demo account's threads
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The demo (LatticeDemoSource) plays the matrix-glib bridge for threads:
 * a GListStore of LatticeThread per room, newest activity first, the
 * summaries under root messages (lattice_timeline_model_set_thread()),
 * and one thread view (a LatticeTimelineModel: the root, then its
 * replies) per thread.  Replies arrive through
 * lattice_demo_threads_add_reply(): the sample conversation at start-up
 * and the demo "server" confirming what a thread controller sent.
 */

#include "lattice.h"
#include "model/lattice-demo-threads-private.h"

#include <string.h>

struct _LatticeDemoThreads
{
	gchar      *own;
	GHashTable *lists;   /* room id -> GListStore of LatticeThread */
	GHashTable *threads; /* "room\nroot" -> LatticeThread */
	GHashTable *views;   /* "room\nroot" -> LatticeTimelineModel */
};

LatticeDemoThreads *
lattice_demo_threads_new(
	const gchar *own_user_id
){
	LatticeDemoThreads *self;

	self = g_new0(LatticeDemoThreads, 1);
	self->own = g_strdup(own_user_id);
	self->lists = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->threads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->views = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self;
}

void
lattice_demo_threads_free(
	LatticeDemoThreads *self
){
	if (self == NULL)
		return;
	g_hash_table_unref(self->views);
	g_hash_table_unref(self->threads);
	g_hash_table_unref(self->lists);
	g_free(self->own);
	g_free(self);
}

/* The room's thread list, made empty on first use. */
static GListStore *
list_of(
	LatticeDemoThreads *self,
	const gchar        *room_id
){
	GListStore *list;

	list = g_hash_table_lookup(self->lists, room_id);
	if (list == NULL)
	{
		list = g_list_store_new(LATTICE_TYPE_THREAD);
		g_hash_table_insert(self->lists, g_strdup(room_id), list);
	}
	return list;
}

GListModel *
lattice_demo_threads_get_list(
	LatticeDemoThreads *self,
	const gchar        *room_id
){
	return G_LIST_MODEL(list_of(self, room_id));
}

LatticeThread *
lattice_demo_threads_lookup(
	LatticeDemoThreads *self,
	const gchar        *room_id,
	const gchar        *root_id
){
	g_autofree gchar *key = g_strdup_printf("%s\n%s", room_id, root_id);

	return g_hash_table_lookup(self->threads, key);
}

/* A message row as event data again (the root copied into a view). */
static LatticeEventData *
data_from_item(
	LatticeTimelineItem *item
){
	LatticeEventData *data;

	data = lattice_event_data_new(lattice_timeline_item_get_event_id(item), lattice_timeline_item_get_sender_id(item),
	                              lattice_timeline_item_get_timestamp(item), lattice_timeline_item_get_kind(item));
	lattice_event_data_set_sender_profile(data, lattice_timeline_item_get_sender_name(item),
	                                      lattice_timeline_item_get_avatar_mxc(item));
	lattice_event_data_set_body(data, lattice_timeline_item_get_body(item),
	                            lattice_timeline_item_get_formatted_body(item));
	lattice_event_data_set_media(data, lattice_timeline_item_get_media_mxc(item),
	                             lattice_timeline_item_get_media_mimetype(item),
	                             lattice_timeline_item_get_media_size(item), lattice_timeline_item_get_media_width(item),
	                             lattice_timeline_item_get_media_height(item),
	                             lattice_timeline_item_get_media_blurhash(item));
	lattice_event_data_set_encryption(data, lattice_timeline_item_get_encrypted(item),
	                                  lattice_timeline_item_get_verification(item));
	return data;
}

/* "Alice Chen: text" (or "You: text"), the first line only. */
static gchar *
preview_of(
	LatticeDemoThreads     *self,
	const LatticeEventData *data
){
	g_autofree gchar *first = NULL;
	gchar *nl;

	first = g_strdup(data->body != NULL ? data->body : "");
	nl = strchr(first, '\n');
	if (nl != NULL)
		*nl = '\0';
	if (g_strcmp0(data->sender, self->own) == 0)
		return g_strdup_printf("You: %s", first);
	return g_strdup_printf("%s: %s", data->sender_name != NULL ? data->sender_name : data->sender, first);
}

/*
 * ensure_thread:
 *
 * The thread of @root_id in @room_id and its view (the root first),
 * made on first use; the main timeline's root row gets the summary.
 * NULL when the root is not a message of the main timeline.
 */
static LatticeThread *
ensure_thread(
	LatticeDemoThreads   *self,
	const gchar          *room_id,
	const gchar          *root_id,
	LatticeTimelineModel *main_timeline
){
	g_autofree gchar *key = NULL;
	LatticeThread *thread;
	LatticeTimelineItem *root;
	g_autoptr(LatticeEventData) data = NULL;
	g_autofree gchar *preview = NULL;
	LatticeTimelineModel *view;

	key = g_strdup_printf("%s\n%s", room_id, root_id);
	thread = g_hash_table_lookup(self->threads, key);
	if (thread != NULL)
		return thread;
	root = (main_timeline != NULL) ? lattice_timeline_model_lookup(main_timeline, root_id, NULL) : NULL;
	if (root == NULL)
		return NULL;
	data = data_from_item(root);
	preview = preview_of(self, data);
	thread = lattice_thread_new(room_id, root_id);
	lattice_thread_set_root(thread, data->sender_name, preview, data->timestamp_ms);
	lattice_thread_set_summary(thread, 0, g_strcmp0(data->sender, self->own) == 0);
	g_hash_table_insert(self->threads, g_strdup(key), thread);
	view = lattice_timeline_model_new(self->own);
	lattice_timeline_model_append_event(view, data);
	g_hash_table_insert(self->views, g_steal_pointer(&key), view);
	lattice_timeline_model_set_thread(main_timeline, thread);
	g_list_store_append(list_of(self, room_id), thread);
	return thread;
}

LatticeTimelineModel *
lattice_demo_threads_get_view(
	LatticeDemoThreads   *self,
	const gchar          *room_id,
	const gchar          *root_id,
	LatticeTimelineModel *main_timeline
){
	g_autofree gchar *key = NULL;

	if (room_id == NULL || root_id == NULL || ensure_thread(self, room_id, root_id, main_timeline) == NULL)
		return NULL;
	key = g_strdup_printf("%s\n%s", room_id, root_id);
	return g_hash_table_lookup(self->views, key);
}

/*
 * lattice_demo_threads_add_reply:
 *
 * @reply (with thread_root set) goes into its thread view; the thread's
 * count, newest reply, participation and (when @unread) its unread count
 * follow, and the list is re-ordered by activity.
 */
void
lattice_demo_threads_add_reply(
	LatticeDemoThreads     *self,
	const gchar            *room_id,
	LatticeTimelineModel   *main_timeline,
	const LatticeEventData *reply,
	gboolean                unread
){
	LatticeThread *thread;
	LatticeTimelineModel *view;
	g_autofree gchar *preview = NULL;

	if (reply->thread_root == NULL)
		return;
	thread = ensure_thread(self, room_id, reply->thread_root, main_timeline);
	view = lattice_demo_threads_get_view(self, room_id, reply->thread_root, main_timeline);
	if (thread == NULL || view == NULL)
		return;
	lattice_timeline_model_append_event(view, reply);
	if (reply->relation != LATTICE_EVENT_RELATION_NONE)
		return;
	preview = preview_of(self, reply);
	lattice_thread_set_latest(thread, reply->sender_name, preview, reply->timestamp_ms);
	lattice_thread_set_summary(thread, lattice_thread_get_reply_count(thread) + 1,
	                           lattice_thread_get_participated(thread) || g_strcmp0(reply->sender, self->own) == 0);
	if (unread)
		lattice_thread_set_unread(thread, lattice_thread_get_unread_count(thread) + 1,
		                          lattice_thread_get_highlight_count(thread));
	g_list_store_sort(list_of(self, room_id), lattice_thread_compare_activity, NULL);
}

void
lattice_demo_threads_mark_read(
	LatticeDemoThreads *self,
	const gchar        *room_id,
	const gchar        *root_id
){
	LatticeThread *thread;

	thread = lattice_demo_threads_lookup(self, room_id, root_id);
	if (thread != NULL)
		lattice_thread_set_unread(thread, 0, 0);
}
