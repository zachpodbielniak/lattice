/* lattice-account-people.c - the people an account shares rooms with
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_account_list_people_async() reads the member lists matrix-glib
 * holds: no request is made, and a room whose members were never loaded
 * (matrix.lazy_load_members) gives those the sync named.  Only joined
 * rooms count: an invitation does not make a stranger somebody the user
 * knows.  The lists belong to the main loop and can be long, so they are
 * read a piece at a time between its other work.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "model/lattice-people-private.h"

#include <matrix-glib.h>

/* members looked at in one turn of the main loop */
#define PEOPLE_PER_TURN (1000)

typedef struct
{
	LatticePeopleGatherer *gatherer;
	GPtrArray             *lists;     /* GListModel of MatrixRoomMember, one per room */
	GArray                *sizes;     /* guint: each room's size */
	guint                  room;      /* the list being read */
	guint                  position;  /* and where in it */
} Listing;

static void
listing_free(
	gpointer data
){
	Listing *l = data;

	lattice_people_gatherer_free(l->gatherer);
	g_ptr_array_unref(l->lists);
	g_array_unref(l->sizes);
	g_free(l);
}

/* Whom the account keeps direct chats with (m.direct), and when they were
 * last active.  A room it left does not count. */
static void
add_direct_chats(
	LatticeAccount        *self,
	MatrixClient          *client,
	LatticePeopleGatherer *gatherer
){
	JsonObject *direct = matrix_client_get_account_data(client, "m.direct");
	LatticeRoomListModel *items = lattice_account_get_rooms(self);
	g_autoptr(GList) users = direct != NULL ? json_object_get_members(direct) : NULL;
	GList *l;

	for (l = users; l != NULL; l = l->next)
	{
		g_auto(GStrv) rooms = NULL;
		guint i;

		if (!matrix_id_is_valid_user_id(l->data))
			continue;
		rooms = matrix_client_get_direct_rooms(client, l->data);
		for (i = 0; rooms != NULL && rooms[i] != NULL; i++)
		{
			MatrixRoom *room = matrix_client_get_room(client, rooms[i]);
			LatticeRoomListItem *item;

			if (room == NULL || matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
				continue;
			item = items != NULL ? lattice_room_list_model_lookup(items, rooms[i]) : NULL;
			lattice_people_gatherer_add_direct(gatherer, l->data,
			                                   item != NULL ? lattice_room_list_item_get_last_activity(item) : 0);
		}
	}
}

static gboolean
read_some(
	gpointer user_data
){
	GTask *task = user_data;
	Listing *l = g_task_get_task_data(task);
	guint left = PEOPLE_PER_TURN;

	if (g_task_return_error_if_cancelled(task))
		return G_SOURCE_REMOVE;
	while (left > 0 && l->room < l->lists->len)
	{
		/* a list can change between two turns: an item may be gone */
		g_autoptr(MatrixRoomMember) member = g_list_model_get_item(g_ptr_array_index(l->lists, l->room), l->position);
		MatrixMembership membership;

		if (member == NULL)
		{
			l->room++;
			l->position = 0;
			left--;
			continue;
		}
		membership = matrix_room_member_get_membership(member);
		if (membership == MATRIX_MEMBERSHIP_JOIN || membership == MATRIX_MEMBERSHIP_INVITE)
			lattice_people_gatherer_add(l->gatherer, matrix_room_member_get_user_id(member),
			                            matrix_room_member_get_display_name(member),
			                            matrix_room_member_get_avatar_url(member),
			                            g_array_index(l->sizes, guint, l->room));
		l->position++;
		left--;
	}
	if (l->room < l->lists->len)
		return G_SOURCE_CONTINUE;
	g_task_return_pointer(task, lattice_people_gatherer_finish(l->gatherer), g_object_unref);
	return G_SOURCE_REMOVE;
}

/* The daemon's list, in its order. */
static void
on_remote_people(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	g_autoptr(JsonObject) answer = NULL;
	GListStore *people;
	JsonArray *list;
	GError *error = NULL;
	guint i;

	(void)source;
	answer = g_task_propagate_pointer(G_TASK(result), &error);
	if (answer == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	people = g_list_store_new(LATTICE_TYPE_MEMBER);
	list = lattice_ipc_get_array(answer, "people");
	for (i = 0; list != NULL && i < json_array_get_length(list) && i < LATTICE_PEOPLE_MAX; i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		g_autoptr(LatticeMember) member = JSON_NODE_HOLDS_OBJECT(node)
			? lattice_ipc_member_from_json(json_node_get_object(node)) : NULL;

		if (member != NULL)
			g_list_store_append(people, member);
	}
	g_task_return_pointer(task, people, g_object_unref);
}

/**
 * lattice_account_list_people_async:
 * @self: a #LatticeAccount
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_list_people_finish()
 * @user_data: data for @callback
 *
 * The people in the account's rooms, to offer where one is named (an
 * invitation, a new room): whom it has direct chats with first, the
 * latest before the others; then who shares the most rooms.  The account
 * itself and ignored users are left out.  Nothing is asked of the server.
 */
void
lattice_account_list_people_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(GSource) source = NULL;
	g_auto(GStrv) ignored = NULL;
	LatticeRemoteAccount *remote;
	MatrixClient *client;
	GListModel *rooms;
	Listing *l;
	guint i;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_list_people_async);
	remote = lattice_account_get_remote_internal(self);
	if (remote != NULL)
	{
		lattice_remote_account_run_object(remote, "account.people", json_object_new(),
		                                  g_task_new(self, cancellable, on_remote_people, g_steal_pointer(&task)));
		return;
	}
	client = lattice_account_get_client_internal(self);
	if (client == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		return;
	}
	ignored = lattice_account_get_ignored_users(self);
	l = g_new0(Listing, 1);
	l->gatherer = lattice_people_gatherer_new(lattice_account_get_user_id(self), (const gchar * const *)ignored);
	l->lists = g_ptr_array_new_with_free_func(g_object_unref);
	l->sizes = g_array_new(FALSE, FALSE, sizeof(guint));
	g_task_set_task_data(task, l, listing_free);
	add_direct_chats(self, client, l->gatherer);
	rooms = matrix_client_get_rooms(client);
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(MatrixRoom) room = g_list_model_get_item(rooms, i);
		guint size;

		if (matrix_room_get_membership(room) != MATRIX_MEMBERSHIP_JOIN)
			continue;
		size = matrix_room_get_joined_member_count(room);
		g_ptr_array_add(l->lists, g_object_ref(matrix_room_get_members(room)));
		g_array_append_val(l->sizes, size);
	}
	source = g_idle_source_new();
	g_task_attach_source(task, source, read_some);
}

/**
 * lattice_account_list_people_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of #LatticeMember, at
 *   most %LATTICE_PEOPLE_MAX, or %NULL on error
 */
GListModel *
lattice_account_list_people_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}
