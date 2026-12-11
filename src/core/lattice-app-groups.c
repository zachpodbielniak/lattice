/* lattice-app-groups.c - the room list's groups: moving rooms, ordering groups
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The user's groups of the room list (lattice-room-group.c has the
 * rules).  A room's group is one tag on the room: moving it adds the new
 * group's tag and takes off every other group tag it has (m.favourite,
 * m.lowpriority, u.*), so a room is in one group; People and Rooms are
 * "no group tag".  The order of the groups is the room list model's,
 * stored with the account.  For a signed-in account the tags and the
 * order go to the homeserver (LatticeAccount, the sync bridge; matrix-glib
 * applies what the server accepted at once); the offline demo keeps them
 * in memory (LatticeDemoSource).  The order changes in the list at once
 * either way.
 *
 * Every frontend reaches this through the functions below, and through
 * the composer commands the chat controller hands on (the command hook):
 *
 *   /group               where this room is, and the groups
 *   /group NAME          move this room to NAME (a new name makes a group)
 *   /ungroup             back to People or Rooms
 *   /groups              the groups, in order
 *   /groups up NAME      one place earlier (down: later)
 *   /groups rename OLD = NEW
 *   /groups delete NAME  its rooms go back to People or Rooms
 *   /groups collapse NAME, /groups expand NAME
 *
 * A collapsed group's rooms fold into one row (lattice_room_list_model_set_collapsed_groups());
 * which groups are collapsed is stored with the order.
 */

#include "lattice.h"
#include "model/lattice-chat-actions-private.h"
#include "core/lattice-app-groups-private.h"

#include <string.h>

/* Whether @tag decides a group (lattice moves rooms out of these). */
static gboolean
is_group_tag(
	const gchar *tag
){
	switch (lattice_room_group_kind_for_id(tag))
	{
	case LATTICE_ROOM_GROUP_KIND_FAVOURITES:
	case LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY:
		return TRUE;
	case LATTICE_ROOM_GROUP_KIND_CUSTOM:
		return lattice_room_group_id_is_valid(tag);
	case LATTICE_ROOM_GROUP_KIND_INVITES:
	case LATTICE_ROOM_GROUP_KIND_PEOPLE:
	case LATTICE_ROOM_GROUP_KIND_ROOMS:
	default:
		return FALSE;
	}
}

/*
 * retag:
 *
 * Gives @room_id the tags @add and takes @remove off: on the server for
 * an account (added first, so the room is never in no group on the way),
 * in memory for the demo.
 */
static void
retag(
	LatticeApp          *self,
	LatticeRoomListItem *item,
	const gchar         *add,
	const gchar * const *remove
){
	LatticeDemoSource *demo = lattice_app_get_demo_source_internal(self);
	LatticeAccount *account = lattice_app_get_active_account(self);
	const gchar *room_id = lattice_room_list_item_get_room_id(item);
	guint i;

	if (demo != NULL)
	{
		const gchar * const *tags = lattice_room_list_item_get_tags(item);
		g_autoptr(GPtrArray) next = g_ptr_array_new();

		for (i = 0; tags != NULL && tags[i] != NULL; i++)
			if (!g_strv_contains(remove, tags[i]) && g_strcmp0(tags[i], add) != 0)
				g_ptr_array_add(next, (gpointer)tags[i]);
		if (add != NULL)
			g_ptr_array_add(next, (gpointer)add);
		g_ptr_array_add(next, NULL);
		lattice_demo_source_set_room_tags(demo, room_id, (const gchar * const *)next->pdata);
		return;
	}
	if (account == NULL)
		return;
	if (add != NULL)
		lattice_account_set_room_tag(account, room_id, add, TRUE);
	for (i = 0; remove[i] != NULL; i++)
		lattice_account_set_room_tag(account, room_id, remove[i], FALSE);
}

/*
 * group_tags_of:
 *
 * The group tags @item has: its tags, or, for a room the list knows only
 * by its flags (the demo), the tags those flags stand for.
 */
static GPtrArray *
group_tags_of(
	LatticeRoomListItem *item
){
	const gchar * const *tags = lattice_room_list_item_get_tags(item);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; tags != NULL && tags[i] != NULL; i++)
		if (is_group_tag(tags[i]))
			g_ptr_array_add(out, g_strdup(tags[i]));
	if (tags == NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_FAVOURITE))
		g_ptr_array_add(out, g_strdup(LATTICE_ROOM_GROUP_FAVOURITES));
	if (tags == NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_LOW_PRIORITY))
		g_ptr_array_add(out, g_strdup(LATTICE_ROOM_GROUP_LOW_PRIORITY));
	return out;
}

/* The order now, as a copy to change. */
static GPtrArray *
order_copy(
	LatticeRoomListModel *rooms
){
	const gchar * const *order = lattice_room_list_model_get_group_order(rooms);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
	guint i;

	for (i = 0; order[i] != NULL; i++)
		g_ptr_array_add(out, g_strdup(order[i]));
	return out;
}

static gint
order_find(
	GPtrArray   *order,
	const gchar *id
){
	guint i;

	for (i = 0; i < order->len; i++)
		if (strcmp(g_ptr_array_index(order, i), id) == 0)
			return (gint)i;
	return -1;
}

/* Shows @order at once and stores it (the account) or keeps it (the demo). */
static void
order_save(
	LatticeApp *self,
	GPtrArray  *order
){
	LatticeAccount *account = lattice_app_get_active_account(self);

	g_ptr_array_add(order, NULL);
	if (lattice_app_get_demo_source_internal(self) == NULL && account != NULL)
		lattice_account_set_room_group_order(account, (const gchar * const *)order->pdata);
	else
		lattice_room_list_model_set_group_order(lattice_app_get_rooms(self), (const gchar * const *)order->pdata);
	g_ptr_array_remove_index(order, order->len - 1);
}

/* The rooms model, or an error when there is none (signed out). */
static LatticeRoomListModel *
rooms_or_error(
	LatticeApp  *self,
	GError     **error
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self);

	if (rooms == NULL || (lattice_app_get_demo_source_internal(self) == NULL && lattice_app_get_active_account(self) == NULL))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Groups need a signed-in account");
		return NULL;
	}
	return rooms;
}

/**
 * lattice_app_add_room_group:
 * @self: a #LatticeApp
 * @name: the group's name, as the user typed it
 * @error: return location for a #GError
 *
 * Makes a group of the user's (`u.<name>`), placed before Rooms, unless
 * it exists; a built-in's name names the built-in.  Its rooms come from
 * lattice_app_set_room_group().  %LATTICE_ERROR_INVALID for a name
 * lattice_room_group_id_for_name() refuses, or when there are already
 * %LATTICE_ROOM_GROUP_MAX_GROUPS groups.
 *
 * Returns: (transfer full) (nullable): the group's id
 */
gchar *
lattice_app_add_room_group(
	LatticeApp   *self,
	const gchar  *name,
	GError      **error
){
	LatticeRoomListModel *rooms;
	g_autoptr(GPtrArray) order = NULL;
	g_autofree gchar *id = NULL;
	gint at;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL)
		return NULL;
	id = lattice_room_group_id_for_name(name, error);
	if (id == NULL)
		return NULL;
	order = order_copy(rooms);
	if (order_find(order, id) >= 0)
		return g_steal_pointer(&id);
	if (order->len >= LATTICE_ROOM_GROUP_MAX_GROUPS)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "There can be at most %d groups",
		            LATTICE_ROOM_GROUP_MAX_GROUPS);
		return NULL;
	}
	at = order_find(order, LATTICE_ROOM_GROUP_ROOMS);
	g_ptr_array_insert(order, at >= 0 ? at : (gint)order->len, g_strdup(id));
	order_save(self, order);
	return g_steal_pointer(&id);
}

/**
 * lattice_app_set_room_group:
 * @self: a #LatticeApp
 * @room_id: a room in the list
 * @group_id: (nullable): a group's id (lattice_room_list_model_list_groups(),
 *   lattice_app_add_room_group()); %NULL, `people` or `rooms` take the
 *   room out of its group
 * @error: return location for a #GError
 *
 * Moves a room to a group: the group's tag goes on, every other group
 * tag comes off.  A group of the user's not yet in the order is added
 * to it.  %LATTICE_ERROR_NOT_FOUND for a room the list does not have,
 * %LATTICE_ERROR_INVALID for an invitation (accept it first) or an id
 * that is no group.
 *
 * Returns: %TRUE if the move was started
 */
gboolean
lattice_app_set_room_group(
	LatticeApp   *self,
	const gchar  *room_id,
	const gchar  *group_id,
	GError      **error
){
	LatticeRoomListModel *rooms;
	LatticeRoomListItem *item;
	g_autoptr(GPtrArray) remove = NULL;
	g_autoptr(GPtrArray) have = NULL;
	const gchar *add;
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL)
		return FALSE;
	item = lattice_room_list_model_lookup(rooms, room_id);
	if (item == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "That room is not in the list");
		return FALSE;
	}
	if (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "Accept the invitation before putting the room in a group");
		return FALSE;
	}
	if (group_id != NULL && !lattice_room_group_id_is_valid(group_id))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "That is not a group");
		return FALSE;
	}
	if (g_strcmp0(group_id, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "Smart folders hold saved queries, not rooms");
		return FALSE;
	}
	add = (group_id != NULL && is_group_tag(group_id)) ? group_id : NULL;
	/* People and Rooms are where a room in no group is, by its kind: a
	 * room dropped on the wrong one is told so */
	if (g_strcmp0(group_id, LATTICE_ROOM_GROUP_PEOPLE) == 0 &&
	    !(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_DM))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "People holds direct chats; this room goes to Rooms when it is in no group");
		return FALSE;
	}
	if (g_strcmp0(group_id, LATTICE_ROOM_GROUP_ROOMS) == 0 &&
	    (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_DM))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "A direct chat goes to People when it is in no group");
		return FALSE;
	}
	if (group_id != NULL && g_strcmp0(group_id, LATTICE_ROOM_GROUP_INVITES) == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Rooms cannot be put with the invitations");
		return FALSE;
	}
	/* a group of the user's not in the order yet joins it */
	if (add != NULL && lattice_room_group_kind_for_id(add) == LATTICE_ROOM_GROUP_KIND_CUSTOM)
	{
		g_autoptr(GPtrArray) order = order_copy(rooms);

		if (order_find(order, add) < 0)
		{
			g_autofree gchar *made = lattice_app_add_room_group(self, add, error);

			if (made == NULL)
				return FALSE;
		}
	}
	have = group_tags_of(item);
	remove = g_ptr_array_new();
	for (i = 0; i < have->len; i++)
		if (g_strcmp0(g_ptr_array_index(have, i), add) != 0)
			g_ptr_array_add(remove, g_ptr_array_index(have, i));
	g_ptr_array_add(remove, NULL);
	/* nothing to change: already there */
	if (remove->len == 1 && (add == NULL || g_ptr_array_find_with_equal_func(have, add, g_str_equal, NULL)))
		return TRUE;
	retag(self, item, add, (const gchar * const *)remove->pdata);
	return TRUE;
}

/* Whether the list draws @group_id (the order, or rooms carrying it). */
static gboolean
list_has_group(
	LatticeRoomListModel *rooms,
	const gchar          *group_id
){
	g_autoptr(GListModel) groups = lattice_room_list_model_list_groups(rooms);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);

		if (g_strcmp0(lattice_room_group_get_id(group), group_id) == 0)
			return TRUE;
	}
	return FALSE;
}

/**
 * lattice_app_move_room_group:
 * @self: a #LatticeApp
 * @group_id: a group in the order
 * @delta: places to move it: -1 earlier, 1 later
 * @error: return location for a #GError
 *
 * Reorders the groups.  %LATTICE_ERROR_NOT_FOUND for a group not in the
 * order; at an end it stays (no error).
 *
 * Returns: %TRUE when the order is what was asked
 */
gboolean
lattice_app_move_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	gint          delta,
	GError      **error
){
	LatticeRoomListModel *rooms;
	g_autoptr(GPtrArray) order = NULL;
	gint at;
	gint to;
	gpointer moved;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL)
		return FALSE;
	order = order_copy(rooms);
	at = (group_id != NULL) ? order_find(order, group_id) : -1;
	if (at < 0)
	{
		/* a group rooms carry that the order lacks (made on another
		 * device): add it, then move it */
		if (group_id != NULL && lattice_room_group_kind_for_id(group_id) == LATTICE_ROOM_GROUP_KIND_CUSTOM &&
		    list_has_group(rooms, group_id))
		{
			g_autofree gchar *made = lattice_app_add_room_group(self, group_id, error);

			if (made == NULL)
				return FALSE;
			g_ptr_array_unref(order);
			order = order_copy(rooms);
			at = order_find(order, group_id);
		}
		if (at < 0)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "There is no such group");
			return FALSE;
		}
	}
	to = CLAMP(at + delta, 0, (gint)order->len - 1);
	if (to == at)
		return TRUE;
	moved = g_ptr_array_steal_index(order, (guint)at);
	g_ptr_array_insert(order, to, moved);
	order_save(self, order);
	return TRUE;
}

/* The rooms carrying @tag. */
static GPtrArray *
rooms_tagged(
	LatticeRoomListModel *rooms,
	const gchar          *tag
){
	g_autoptr(GListModel) all = lattice_room_list_model_list_rooms(rooms);
	GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(all, i);
		const gchar * const *tags = lattice_room_list_item_get_tags(item);

		if (tags != NULL && g_strv_contains(tags, tag))
			g_ptr_array_add(out, g_object_ref(item));
	}
	return out;
}

/* Only the user's own groups can be renamed or deleted. */
static gboolean
check_custom(
	const gchar  *group_id,
	GError      **error
){
	if (group_id == NULL || lattice_room_group_kind_for_id(group_id) != LATTICE_ROOM_GROUP_KIND_CUSTOM ||
	    !lattice_room_group_id_is_valid(group_id))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "Only your own groups can be renamed or deleted");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_app_rename_room_group:
 * @self: a #LatticeApp
 * @group_id: one of the user's groups (`u.*`)
 * @name: its new name
 * @error: return location for a #GError
 *
 * Renames a group of the user's: its rooms get the new tag in place of
 * the old, and the order keeps its place.  %LATTICE_ERROR_INVALID for a
 * built-in, a bad name, or a name another group has.
 *
 * Returns: (transfer full) (nullable): the group's new id
 */
gchar *
lattice_app_rename_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	const gchar  *name,
	GError      **error
){
	LatticeRoomListModel *rooms;
	g_autoptr(GPtrArray) order = NULL;
	g_autoptr(GPtrArray) tagged = NULL;
	g_autofree gchar *id = NULL;
	const gchar *remove[2] = { NULL, NULL };
	gint at;
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), NULL);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL || !check_custom(group_id, error))
		return NULL;
	id = lattice_room_group_id_for_name(name, error);
	if (id == NULL)
		return NULL;
	if (g_strcmp0(id, group_id) == 0)
		return g_steal_pointer(&id);
	order = order_copy(rooms);
	if (lattice_room_group_kind_for_id(id) != LATTICE_ROOM_GROUP_KIND_CUSTOM || order_find(order, id) >= 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "Another group has that name");
		return NULL;
	}
	/* the order: the new name where the old one was */
	at = order_find(order, group_id);
	if (at < 0)
		at = order_find(order, LATTICE_ROOM_GROUP_ROOMS);
	else
		g_ptr_array_remove_index(order, (guint)at);
	g_ptr_array_insert(order, at >= 0 ? at : (gint)order->len, g_strdup(id));
	order_save(self, order);
	/* the rooms: the new tag on, the old one off */
	remove[0] = group_id;
	tagged = rooms_tagged(rooms, group_id);
	for (i = 0; i < tagged->len; i++)
		retag(self, g_ptr_array_index(tagged, i), id, remove);
	return g_steal_pointer(&id);
}

/**
 * lattice_app_remove_room_group:
 * @self: a #LatticeApp
 * @group_id: one of the user's groups (`u.*`)
 * @error: return location for a #GError
 *
 * Deletes a group of the user's: its rooms go back to People or Rooms
 * (the tag comes off them) and it leaves the order.
 * %LATTICE_ERROR_INVALID for a built-in.
 *
 * Returns: %TRUE when it was started
 */
gboolean
lattice_app_remove_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	GError      **error
){
	LatticeRoomListModel *rooms;
	g_autoptr(GPtrArray) order = NULL;
	g_autoptr(GPtrArray) tagged = NULL;
	const gchar *remove[2] = { NULL, NULL };
	gint at;
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL || !check_custom(group_id, error))
		return FALSE;
	remove[0] = group_id;
	tagged = rooms_tagged(rooms, group_id);
	for (i = 0; i < tagged->len; i++)
		retag(self, g_ptr_array_index(tagged, i), NULL, remove);
	order = order_copy(rooms);
	at = order_find(order, group_id);
	if (at >= 0)
	{
		g_ptr_array_remove_index(order, (guint)at);
		order_save(self, order);
	}
	return TRUE;
}

/**
 * lattice_app_set_room_group_collapsed:
 * @self: a #LatticeApp
 * @group_id: a group (lattice_room_group_id_is_valid())
 * @collapsed: %TRUE to fold its rooms into one row
 * @error: return location for a #GError
 *
 * Collapses or expands a group of the room list.  Shown at once; stored
 * with the account (the demo keeps it in memory).  %LATTICE_ERROR_INVALID
 * for an id that is no group.
 *
 * Returns: %TRUE when done
 */
gboolean
lattice_app_set_room_group_collapsed(
	LatticeApp   *self,
	const gchar  *group_id,
	gboolean      collapsed,
	GError      **error
){
	LatticeRoomListModel *rooms;
	LatticeAccount *account;
	const gchar * const *now;
	g_autoptr(GPtrArray) next = g_ptr_array_new();
	guint i;

	g_return_val_if_fail(LATTICE_IS_APP(self), FALSE);
	rooms = rooms_or_error(self, error);
	if (rooms == NULL)
		return FALSE;
	if (!lattice_room_group_id_is_valid(group_id))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "That is not a group");
		return FALSE;
	}
	if (lattice_room_list_model_get_group_collapsed(rooms, group_id) == !!collapsed)
		return TRUE;
	now = lattice_room_list_model_get_collapsed_groups(rooms);
	for (i = 0; now[i] != NULL; i++)
		if (strcmp(now[i], group_id) != 0)
			g_ptr_array_add(next, (gpointer)now[i]);
	if (collapsed)
		g_ptr_array_add(next, (gpointer)group_id);
	g_ptr_array_add(next, NULL);
	account = lattice_app_get_active_account(self);
	if (lattice_app_get_demo_source_internal(self) == NULL && account != NULL)
		lattice_account_set_room_groups_collapsed(account, (const gchar * const *)next->pdata);
	else
		lattice_room_list_model_set_collapsed_groups(rooms, (const gchar * const *)next->pdata);
	return TRUE;
}

/* ── the composer commands ───────────────────────────────────────────── */

/*
 * find_group:
 *
 * The group the user named: one the list has, by name (any case) or id;
 * else the id lattice_room_group_id_for_name() makes (a built-in's name,
 * or a new group's).  NULL with an error for a name that cannot be one.
 */
static gchar *
find_group(
	LatticeRoomListModel  *rooms,
	const gchar           *name,
	GError               **error
){
	g_autoptr(GListModel) groups = lattice_room_list_model_list_groups(rooms);
	g_autofree gchar *trimmed = g_strstrip(g_strdup(name));
	g_autofree gchar *folded = g_utf8_casefold(trimmed, -1);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);
		g_autofree gchar *group_folded = g_utf8_casefold(lattice_room_group_get_name(group), -1);

		if (strcmp(group_folded, folded) == 0 || strcmp(lattice_room_group_get_id(group), trimmed) == 0)
			return g_strdup(lattice_room_group_get_id(group));
	}
	/* the smart folders' section collapses too (nothing else applies) */
	if (strcmp(folded, "smart folders") == 0 || strcmp(trimmed, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
		return g_strdup(LATTICE_ROOM_GROUP_SMART_FOLDERS);
	return lattice_room_group_id_for_name(trimmed, error);
}

/* "Favourites, People, Work, Rooms, Low priority" */
static gchar *
describe_groups(
	LatticeRoomListModel *rooms
){
	g_autoptr(GListModel) groups = lattice_room_list_model_list_groups(rooms);
	GString *out = g_string_new(NULL);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);

		g_string_append_printf(out, "%s%s%s", i > 0 ? ", " : "", lattice_room_group_get_name(group),
		                       lattice_room_list_model_get_group_collapsed(rooms, lattice_room_group_get_id(group))
		                       ? " (collapsed)" : "");
	}
	return g_string_free(out, FALSE);
}

/*
 * lattice_app_run_group_command_internal:
 *
 * The chat controller's command hook (set on every controller the app
 * makes): /group, /ungroup and /groups for @controller's room.
 */
gboolean
lattice_app_run_group_command_internal(
	LatticeChatController  *controller,
	const gchar            *name,
	const gchar            *args,
	gchar                 **feedback,
	GError                **error,
	gpointer                data
){
	LatticeApp *self = LATTICE_APP(data);
	LatticeRoomListModel *rooms;
	const gchar *room_id = lattice_chat_controller_get_room_id(controller);
	g_autofree gchar *arg = g_strstrip(g_strdup(args != NULL ? args : ""));
	g_autofree gchar *line = NULL;

	rooms = rooms_or_error(self, error);
	if (rooms == NULL)
		return FALSE;
	if (strcmp(name, "ungroup") == 0)
	{
		const gchar *now;
		g_autofree gchar *where = NULL;

		if (!lattice_app_set_room_group(self, room_id, NULL, error))
			return FALSE;
		now = lattice_room_list_model_get_group_id(rooms, room_id);
		where = lattice_room_group_name_for_id(now);
		line = g_strdup_printf("This room is back in %s", where);
	}
	else if (strcmp(name, "group") == 0 && *arg == '\0')
	{
		g_autofree gchar *where = lattice_room_group_name_for_id(lattice_room_list_model_get_group_id(rooms, room_id));
		g_autofree gchar *all = describe_groups(rooms);

		line = g_strdup_printf("This room is in %s. Groups: %s", where, all);
	}
	else if (strcmp(name, "group") == 0)
	{
		g_autofree gchar *id = find_group(rooms, arg, error);
		g_autofree gchar *group_name = NULL;

		if (id == NULL || !lattice_app_set_room_group(self, room_id, id, error))
			return FALSE;
		group_name = lattice_room_group_name_for_id(id);
		line = g_strdup_printf("Moved to %s", group_name);
	}
	else if (*arg == '\0')
	{
		g_autofree gchar *all = describe_groups(rooms);

		line = g_strdup_printf("Groups: %s", all);
	}
	else
	{
		g_auto(GStrv) words = g_strsplit(arg, " ", 2);
		const gchar *rest = (words[1] != NULL) ? words[1] : "";

		if (strcmp(words[0], "up") == 0 || strcmp(words[0], "down") == 0)
		{
			g_autofree gchar *id = find_group(rooms, rest, error);

			if (id == NULL ||
			    !lattice_app_move_room_group(self, id, strcmp(words[0], "up") == 0 ? -1 : 1, error))
				return FALSE;
		}
		else if (strcmp(words[0], "rename") == 0)
		{
			g_auto(GStrv) names = g_strsplit(rest, "=", 2);
			g_autofree gchar *id = NULL;
			g_autofree gchar *renamed = NULL;

			if (names[0] == NULL || names[1] == NULL)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "/groups rename old name = new name");
				return FALSE;
			}
			id = find_group(rooms, names[0], error);
			if (id == NULL)
				return FALSE;
			renamed = lattice_app_rename_room_group(self, id, names[1], error);
			if (renamed == NULL)
				return FALSE;
		}
		else if (strcmp(words[0], "collapse") == 0 || strcmp(words[0], "expand") == 0)
		{
			g_autofree gchar *id = find_group(rooms, rest, error);

			if (id == NULL ||
			    !lattice_app_set_room_group_collapsed(self, id, strcmp(words[0], "collapse") == 0, error))
				return FALSE;
		}
		else if (strcmp(words[0], "delete") == 0)
		{
			g_autofree gchar *id = find_group(rooms, rest, error);

			if (id == NULL || !lattice_app_remove_room_group(self, id, error))
				return FALSE;
		}
		else
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    "/groups [up|down name | collapse|expand name | rename old = new | delete name]");
			return FALSE;
		}
		{
			g_autofree gchar *all = describe_groups(rooms);

			line = g_strdup_printf("Groups: %s", all);
		}
	}
	if (feedback != NULL)
		*feedback = g_steal_pointer(&line);
	return TRUE;
}
