/* lattice-room-list-model.c - the sorted, filtered room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every room the account is in, as a GListModel of LatticeRoomListItem
 * in the order both frontends draw it:
 *
 *   1. favourites,
 *   2. ordinary rooms,
 *   3. low priority,
 *
 * each by latest activity (newest first), then by name and id so the
 * order is total and stable.  Filters (a kind, a space, search text that
 * matches the name, alias or id case-insensitively) narrow what is
 * shown.  Each change is reported with one exact items-changed (see
 * lattice-list-diff-private.h): a room whose activity moves it up
 * replaces the span it crossed; a count change in place is (i, 1, 1).
 */

#include "lattice.h"
#include "model/lattice-room-list-item-private.h"
#include "model/lattice-list-diff-private.h"

#include <string.h>

struct _LatticeRoomListModel
{
	GObject            parent_instance;

	GHashTable        *rooms;   /* room id -> LatticeRoomListItem */
	GPtrArray         *items;   /* what the GListModel shows */
	GHashTable        *dirty;
	gchar             *filter_text; /* case-folded */
	LatticeRoomFilter  filter;
	gchar             *space;
};

static void lattice_room_list_model_list_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeRoomListModel, lattice_room_list_model, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, lattice_room_list_model_list_init))

static const GEnumValue filter_values[] = {
	{ LATTICE_ROOM_FILTER_ALL, "LATTICE_ROOM_FILTER_ALL", "all" },
	{ LATTICE_ROOM_FILTER_DMS, "LATTICE_ROOM_FILTER_DMS", "dms" },
	{ LATTICE_ROOM_FILTER_GROUPS, "LATTICE_ROOM_FILTER_GROUPS", "groups" },
	{ LATTICE_ROOM_FILTER_UNREAD, "LATTICE_ROOM_FILTER_UNREAD", "unread" },
	{ LATTICE_ROOM_FILTER_FAVOURITES, "LATTICE_ROOM_FILTER_FAVOURITES", "favourites" },
	{ LATTICE_ROOM_FILTER_INVITES, "LATTICE_ROOM_FILTER_INVITES", "invites" },
	{ LATTICE_ROOM_FILTER_SPACES, "LATTICE_ROOM_FILTER_SPACES", "spaces" },
	{ 0, NULL, NULL }
};

/**
 * lattice_room_filter_get_type:
 *
 * Returns: the #GType of #LatticeRoomFilter
 */
GType
lattice_room_filter_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeRoomFilter"), filter_values));
	return (GType)id;
}

/* ── GListModel ──────────────────────────────────────────────────────── */

static GType
list_get_item_type(
	GListModel *list
){
	return LATTICE_TYPE_ROOM_LIST_ITEM;
}

static guint
list_get_n_items(
	GListModel *list
){
	return LATTICE_ROOM_LIST_MODEL(list)->items->len;
}

static gpointer
list_get_item(
	GListModel *list,
	guint       position
){
	LatticeRoomListModel *self;

	self = LATTICE_ROOM_LIST_MODEL(list);
	if (position >= self->items->len)
		return NULL;
	return g_object_ref(self->items->pdata[position]);
}

static void
lattice_room_list_model_list_init(
	GListModelInterface *iface
){
	iface->get_item_type = list_get_item_type;
	iface->get_n_items = list_get_n_items;
	iface->get_item = list_get_item;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_room_list_model_finalize(
	GObject *object
){
	LatticeRoomListModel *self;

	self = LATTICE_ROOM_LIST_MODEL(object);
	g_hash_table_unref(self->rooms);
	g_ptr_array_unref(self->items);
	g_hash_table_unref(self->dirty);
	g_free(self->filter_text);
	g_free(self->space);
	G_OBJECT_CLASS(lattice_room_list_model_parent_class)->finalize(object);
}

static void
lattice_room_list_model_class_init(
	LatticeRoomListModelClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_room_list_model_finalize;
}

static void
lattice_room_list_model_init(
	LatticeRoomListModel *self
){
	self->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->items = g_ptr_array_new_with_free_func(g_object_unref);
	self->dirty = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->filter = LATTICE_ROOM_FILTER_ALL;
}

/* ── ordering and filtering ──────────────────────────────────────────── */

static gint
tier(
	LatticeRoomListItem *item
){
	LatticeRoomFlags flags;

	flags = lattice_room_list_item_get_flags(item);
	if (flags & LATTICE_ROOM_FLAGS_FAVOURITE)
		return 0;
	if (flags & LATTICE_ROOM_FLAGS_LOW_PRIORITY)
		return 2;
	return 1;
}

static gint
compare_rooms(
	gconstpointer pa,
	gconstpointer pb
){
	LatticeRoomListItem *a;
	LatticeRoomListItem *b;
	gint64 ta;
	gint64 tb;
	gint c;

	a = *(LatticeRoomListItem * const *)pa;
	b = *(LatticeRoomListItem * const *)pb;
	if (tier(a) != tier(b))
		return tier(a) - tier(b);
	ta = lattice_room_list_item_get_last_activity(a);
	tb = lattice_room_list_item_get_last_activity(b);
	if (ta != tb)
		return (ta > tb) ? -1 : 1;
	c = strcmp(lattice_room_list_item_get_sort_name(a), lattice_room_list_item_get_sort_name(b));
	if (c != 0)
		return c;
	return strcmp(lattice_room_list_item_get_room_id(a), lattice_room_list_item_get_room_id(b));
}

static gboolean
matches(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item
){
	LatticeRoomFlags flags;

	flags = lattice_room_list_item_get_flags(item);
	switch (self->filter)
	{
	case LATTICE_ROOM_FILTER_SPACES:
		if (!(flags & LATTICE_ROOM_FLAGS_SPACE))
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_DMS:
		if (!(flags & LATTICE_ROOM_FLAGS_DM) || (flags & LATTICE_ROOM_FLAGS_SPACE))
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_GROUPS:
		if ((flags & (LATTICE_ROOM_FLAGS_DM | LATTICE_ROOM_FLAGS_SPACE)) != 0)
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_UNREAD:
		if (lattice_room_list_item_get_unread_count(item) == 0 || (flags & LATTICE_ROOM_FLAGS_SPACE))
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_FAVOURITES:
		if (!(flags & LATTICE_ROOM_FLAGS_FAVOURITE) || (flags & LATTICE_ROOM_FLAGS_SPACE))
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_INVITES:
		if (!(flags & LATTICE_ROOM_FLAGS_INVITE))
			return FALSE;
		break;
	case LATTICE_ROOM_FILTER_ALL:
	default:
		if (flags & LATTICE_ROOM_FLAGS_SPACE)
			return FALSE;
		break;
	}
	if (self->space != NULL && !lattice_room_list_item_in_space(item, self->space))
		return FALSE;
	if (self->filter_text != NULL &&
	    strstr(lattice_room_list_item_get_search_key(item), self->filter_text) == NULL)
		return FALSE;
	return TRUE;
}

static void
rebuild(
	LatticeRoomListModel *self
){
	GPtrArray *next;
	GHashTableIter it;
	gpointer value;

	next = g_ptr_array_new_with_free_func(g_object_unref);
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		if (matches(self, value))
			g_ptr_array_add(next, g_object_ref(value));
	}
	g_ptr_array_sort(next, compare_rooms);
	lattice_list_diff_apply(G_LIST_MODEL(self), &self->items, next, self->dirty);
	g_hash_table_remove_all(self->dirty);
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_room_list_model_new:
 *
 * Returns: (transfer full): an empty room list
 */
LatticeRoomListModel *
lattice_room_list_model_new(void)
{
	return g_object_new(LATTICE_TYPE_ROOM_LIST_MODEL, NULL);
}

/**
 * lattice_room_list_model_update_room:
 * @self: a #LatticeRoomListModel
 * @data: a room's current state
 *
 * Adds the room or updates it in place, re-sorting as needed.
 */
void
lattice_room_list_model_update_room(
	LatticeRoomListModel  *self,
	const LatticeRoomData *data
){
	LatticeRoomListItem *item;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	g_return_if_fail(data != NULL && data->room_id != NULL);
	item = g_hash_table_lookup(self->rooms, data->room_id);
	if (item == NULL)
	{
		item = lattice_room_list_item_new_from_data(data);
		g_hash_table_insert(self->rooms, g_strdup(data->room_id), item);
	}
	else if (lattice_room_list_item_update(item, data))
		g_hash_table_add(self->dirty, item);
	else
		return;
	rebuild(self);
}

/**
 * lattice_room_list_model_remove_room:
 * @self: a #LatticeRoomListModel
 * @room_id: a room id
 *
 * Removes a room (left, forgotten, invite declined).
 *
 * Returns: %FALSE if the room was not in the list
 */
gboolean
lattice_room_list_model_remove_room(
	LatticeRoomListModel *self,
	const gchar          *room_id
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	if (room_id == NULL || !g_hash_table_remove(self->rooms, room_id))
		return FALSE;
	rebuild(self);
	return TRUE;
}

/**
 * lattice_room_list_model_lookup:
 * @self: a #LatticeRoomListModel
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the room's item, shown or filtered
 *   out
 */
LatticeRoomListItem *
lattice_room_list_model_lookup(
	LatticeRoomListModel *self,
	const gchar          *room_id
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	if (room_id == NULL)
		return NULL;
	return g_hash_table_lookup(self->rooms, room_id);
}

/**
 * lattice_room_list_model_get_n_rooms:
 * @self: a #LatticeRoomListModel
 *
 * Returns: every room known, filtered out or not
 */
guint
lattice_room_list_model_get_n_rooms(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), 0);
	return g_hash_table_size(self->rooms);
}

/**
 * lattice_room_list_model_set_filter_text:
 * @self: a #LatticeRoomListModel
 * @text: (nullable): search text; %NULL or empty shows every room
 *
 * Shows only rooms whose name, alias or id contains @text
 * (case-insensitive).
 */
void
lattice_room_list_model_set_filter_text(
	LatticeRoomListModel *self,
	const gchar          *text
){
	g_autofree gchar *valid = NULL;
	gchar *folded;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	folded = NULL;
	if (text != NULL && *text != '\0')
	{
		valid = g_utf8_make_valid(text, -1);
		folded = g_utf8_casefold(valid, -1);
	}
	if (g_strcmp0(folded, self->filter_text) == 0)
	{
		g_free(folded);
		return;
	}
	g_free(self->filter_text);
	self->filter_text = folded;
	rebuild(self);
}

/**
 * lattice_room_list_model_get_filter_text:
 * @self: a #LatticeRoomListModel
 *
 * Returns: (transfer none) (nullable): the case-folded search text
 */
const gchar *
lattice_room_list_model_get_filter_text(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	return self->filter_text;
}

/**
 * lattice_room_list_model_set_filter:
 * @self: a #LatticeRoomListModel
 * @filter: which rooms to show
 *
 * Sets the kind filter.
 */
void
lattice_room_list_model_set_filter(
	LatticeRoomListModel *self,
	LatticeRoomFilter     filter
){
	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	if (self->filter == filter)
		return;
	self->filter = filter;
	rebuild(self);
}

/**
 * lattice_room_list_model_get_filter:
 * @self: a #LatticeRoomListModel
 *
 * Returns: the kind filter
 */
LatticeRoomFilter
lattice_room_list_model_get_filter(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), LATTICE_ROOM_FILTER_ALL);
	return self->filter;
}

/**
 * lattice_room_list_model_set_space:
 * @self: a #LatticeRoomListModel
 * @space_id: (nullable): show only rooms in this space; %NULL for all
 *
 * Sets the space filter.
 */
void
lattice_room_list_model_set_space(
	LatticeRoomListModel *self,
	const gchar          *space_id
){
	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	if (g_strcmp0(self->space, space_id) == 0)
		return;
	g_free(self->space);
	self->space = g_strdup(space_id);
	rebuild(self);
}

/**
 * lattice_room_list_model_get_space:
 * @self: a #LatticeRoomListModel
 *
 * Returns: (transfer none) (nullable): the space filter
 */
const gchar *
lattice_room_list_model_get_space(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	return self->space;
}

/**
 * lattice_room_list_model_get_total_unread:
 * @self: a #LatticeRoomListModel
 *
 * Returns: unread notifications over every room (filters ignored), for
 *   a window title badge or a tray count
 */
guint
lattice_room_list_model_get_total_unread(
	LatticeRoomListModel *self
){
	GHashTableIter it;
	gpointer value;
	guint total;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), 0);
	total = 0;
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		guint n;

		n = lattice_room_list_item_get_unread_count(value);
		total = (total > G_MAXUINT - n) ? G_MAXUINT : total + n;
	}
	return total;
}
