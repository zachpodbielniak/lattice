/* lattice-app-share.c - what another app shares with lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Where a share can go, and the text it becomes.  The rooms the user wrote
 * in last come first: matrix-glib's index of stored events knows them, on
 * its own thread, and no request is made.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"

#include <matrix-glib.h>

/* how many of the user's own messages are looked at: enough to pass a long
 * talk in one room */
#define OWN_MESSAGES (1000)

typedef struct
{
	GListModel *rooms;    /* LatticeRoomListItem: the list when it was asked for */
	guint       max;
} Listing;

static void
listing_free(
	gpointer data
){
	Listing *l = data;

	g_clear_object(&l->rooms);
	g_free(l);
}

static gint
compare_activity(
	gconstpointer a,
	gconstpointer b
){
	gint64 x = lattice_room_list_item_get_last_activity(*(LatticeRoomListItem * const *)a);
	gint64 y = lattice_room_list_item_get_last_activity(*(LatticeRoomListItem * const *)b);

	return x == y ? 0 : x < y ? 1 : -1;
}

/*
 * The answer: the rooms of @own (the user's own messages, the newest first;
 * nullable), then the others by their last activity.
 */
static GListModel *
ordered(
	Listing   *l,
	GPtrArray *own
){
	g_autoptr(GPtrArray) others = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GHashTable) by_id = g_hash_table_new(g_str_hash, g_str_equal);
	GListStore *out = g_list_store_new(LATTICE_TYPE_ROOM_LIST_ITEM);
	guint i;

	for (i = 0; l->rooms != NULL && i < g_list_model_get_n_items(l->rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(l->rooms, i);

		if ((lattice_room_list_item_get_flags(room) &
		     (LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SMART_FOLDER)) != 0)
			continue;
		/* a room can be listed in more than one group */
		if (g_hash_table_contains(by_id, lattice_room_list_item_get_room_id(room)))
			continue;
		g_hash_table_insert(by_id, (gpointer)lattice_room_list_item_get_room_id(room), room);
		g_ptr_array_add(others, g_steal_pointer(&room));
	}
	for (i = 0; own != NULL && i < own->len; i++)
	{
		LatticeRoomListItem *room = g_hash_table_lookup(by_id,
			matrix_indexed_event_get_room_id(g_ptr_array_index(own, i)));

		if (room == NULL)
			continue;
		g_hash_table_remove(by_id, lattice_room_list_item_get_room_id(room));
		if (l->max == 0 || g_list_model_get_n_items(G_LIST_MODEL(out)) < l->max)
			g_list_store_append(out, room);
	}
	g_ptr_array_sort(others, compare_activity);
	for (i = 0; i < others->len; i++)
	{
		LatticeRoomListItem *room = g_ptr_array_index(others, i);

		if (l->max != 0 && g_list_model_get_n_items(G_LIST_MODEL(out)) >= l->max)
			break;
		if (g_hash_table_contains(by_id, lattice_room_list_item_get_room_id(room)))
			g_list_store_append(out, room);
	}
	return G_LIST_MODEL(out);
}

static void
on_own_messages(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(GPtrArray) own = NULL;
	g_autoptr(GError) error = NULL;

	own = matrix_client_query_events_finish(MATRIX_CLIENT(source), result, &error);
	if (g_task_return_error_if_cancelled(task))
		return;
	/* without the index the last activity says it */
	if (own == NULL)
		g_debug("share: no order from the event index: %s", error->message);
	g_task_return_pointer(task, ordered(g_task_get_task_data(task), own), g_object_unref);
}

/**
 * lattice_app_list_share_rooms_async:
 * @self: a #LatticeApp
 * @max: the most rooms wanted; 0 for all of them
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_list_share_rooms_finish()
 * @user_data: data for @callback
 *
 * The rooms of the active account that something can be shared to: those
 * the user wrote in, the latest first, then the others by their last
 * activity.  Spaces, invitations and smart folders are left out.  In the
 * demo and with an account of the daemon all are in the order of their
 * last activity.  Nothing is asked of the server.
 *
 * Since: 0.69.0
 */
void
lattice_app_list_share_rooms_async(
	LatticeApp          *self,
	guint                max,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(MatrixEventQuery) query = NULL;
	LatticeAccount *account;
	LatticeRoomListModel *rooms;
	MatrixClient *client;
	Listing *l;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_list_share_rooms_async);
	rooms = lattice_app_get_rooms(self);
	l = g_new0(Listing, 1);
	l->rooms = rooms != NULL ? g_object_ref(G_LIST_MODEL(rooms)) : NULL;
	l->max = max;
	g_task_set_task_data(task, l, listing_free);
	account = lattice_app_get_demo(self) ? NULL : lattice_app_get_active_account(self);
	client = account != NULL ? lattice_account_get_client_internal(account) : NULL;
	if (client == NULL || lattice_account_get_user_id(account) == NULL)
	{
		g_task_return_pointer(task, ordered(l, NULL), g_object_unref);
		return;
	}
	query = matrix_event_query_new();
	matrix_event_query_add_sender(query, lattice_account_get_user_id(account));
	/* not that the user joined, or changed a name */
	matrix_event_query_add_event_type(query, "m.room.message");
	matrix_event_query_add_event_type(query, "m.room.encrypted");
	matrix_event_query_add_event_type(query, "m.sticker");
	matrix_event_query_set_newest_first(query, TRUE);
	matrix_event_query_set_limit(query, OWN_MESSAGES);
	matrix_client_query_events_async(client, query, cancellable, on_own_messages, g_steal_pointer(&task));
}

/**
 * lattice_app_list_share_rooms_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of
 *   #LatticeRoomListItem, or %NULL when it was cancelled
 *
 * Since: 0.69.0
 */
GListModel *
lattice_app_list_share_rooms_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_app_merge_shared_text:
 * @draft: (nullable): what the composer holds
 * @subject: (nullable): the title the other app gave
 * @text: (nullable): the text it shared
 *
 * The composer's text once something was shared: @text on a line of its
 * own after @draft, which is kept.  @subject is used without a @text only:
 * it repeats what a link says.  Text from another app is never a command: a
 * "/" at the start is written "//", which sends one.
 *
 * Returns: (transfer full): the text, "" for none
 *
 * Since: 0.69.0
 */
gchar *
lattice_app_merge_shared_text(
	const gchar *draft,
	const gchar *subject,
	const gchar *text
){
	const gchar *shared = (text != NULL && *text != '\0') ? text : subject;
	g_autofree gchar *valid = NULL;
	g_autofree gchar *written = NULL;

	if (draft == NULL)
		draft = "";
	if (shared == NULL || *shared == '\0')
		return g_strdup(draft);
	valid = g_utf8_make_valid(shared, -1);
	g_strstrip(valid);
	if (*valid == '\0')
		return g_strdup(draft);
	/* blanks alone are no draft: sending drops them, and a command would be
	 * left at the start */
	written = g_strstrip(g_strdup(draft));
	if (*written == '\0')
		return g_strconcat(*valid == '/' ? "/" : "", valid, NULL);
	return g_strconcat(draft, g_str_has_suffix(draft, "\n") ? "" : "\n", valid, NULL);
}
