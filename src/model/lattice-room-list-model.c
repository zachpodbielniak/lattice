/* lattice-room-list-model.c - the sorted, filtered room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every room the account is in, as a GListModel of LatticeRoomListItem
 * in the order both frontends draw it: by group, in the user's order of
 * groups (lattice-room-group.c: invitations first, then by default
 * Favourites, People, the user's own groups, Rooms, Low priority), and
 * within a group by latest activity (newest first), then by name and id
 * so the order is total and stable.  A room's group comes from its tags
 * (the earliest in the order among m.favourite, m.lowpriority and u.*;
 * without tags, its favourite and low-priority flags), else People for a
 * direct chat and Rooms for the rest.  The frontends draw a header where
 * a group starts (lattice_room_list_model_get_section()).
 *
 * A group can be collapsed (lattice_room_list_model_set_collapsed_groups()):
 * its rooms leave the list, except while a search is typed, and the group
 * is summed up instead (lattice_room_list_model_get_group_summary(): how
 * many rooms, unread, mentions) for the frontend to draw it as one row.
 * The groups that have rooms, collapsed or not, are
 * lattice_room_list_model_list_present_groups(); ::groups-changed tells
 * when they or a collapsed group's sums change.  Filters (a kind, a space, search text that
 * matches the name, alias or id case-insensitively) narrow what is
 * shown.  Smart folders (lattice_room_list_model_set_smart_folders()) are
 * rows of their own, not rooms: a group above every other
 * (LATTICE_ROOM_GROUP_SMART_FOLDERS), in the user's order of folders,
 * shown with no kind filter but "all" and "unread" (a folder with new
 * matches) and matched by name when searching.  Each change is reported with one exact items-changed (see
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
	GPtrArray         *folders; /* LatticeRoomListItem: the smart folders' rows, in order */
	GPtrArray         *items;   /* what the GListModel shows */
	GHashTable        *dirty;
	gchar             *filter_text; /* case-folded */
	LatticeRoomFilter  filter;
	gchar             *space;
	GHashTable        *sub_spaces; /* space id -> GPtrArray of its sub-spaces' ids; NULL until asked for */
	GHashTable        *nested;  /* space id -> set of it and every space below it, as asked for */
	GStrv              order;   /* the user's group order (normalized, no invites) */
	GPtrArray         *groups;  /* gchar*: invites, the order, and u.* tags rooms have that it lacks */
	GHashTable        *group_index; /* group id (in groups) -> index + 1 */
	GStrv              collapsed;   /* collapsed group ids, sorted */
	GHashTable        *summaries;   /* present group id -> guint[3]: rooms, unread, highlights */
	GPtrArray         *present;     /* gchar*: the groups with rooms (filters, not collapse), in order */
	gchar             *signature;   /* what the headers show, to tell when it changed */
	guint              total_unread; /* as last announced (notify::total-unread) */
	LatticeRoomListObserver observer; /* the daemon's, or NULL */
	gpointer           observer_data;
};

enum
{
	PROP_0,
	PROP_TOTAL_UNREAD,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
observe(
	LatticeRoomListModel *self,
	LatticeRoomListOp     op,
	const gchar          *room_id
){
	if (self->observer != NULL)
		self->observer(op, room_id, self->observer_data);
}

void
lattice_room_list_model_set_observer_internal(
	LatticeRoomListModel    *self,
	LatticeRoomListObserver  observer,
	gpointer                 user_data
){
	self->observer = observer;
	self->observer_data = user_data;
}

enum
{
	SIGNAL_GROUPS_CHANGED,
	SIGNAL_SPACES_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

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
	g_clear_pointer(&self->sub_spaces, g_hash_table_unref);
	g_hash_table_unref(self->nested);
	g_hash_table_unref(self->rooms);
	g_ptr_array_unref(self->folders);
	g_ptr_array_unref(self->items);
	g_hash_table_unref(self->dirty);
	g_free(self->filter_text);
	g_free(self->space);
	g_strfreev(self->order);
	g_strfreev(self->collapsed);
	g_hash_table_unref(self->summaries);
	g_ptr_array_unref(self->present);
	g_free(self->signature);
	g_hash_table_unref(self->group_index);
	g_ptr_array_unref(self->groups);
	G_OBJECT_CLASS(lattice_room_list_model_parent_class)->finalize(object);
}

static void
lattice_room_list_model_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	switch (prop_id)
	{
	case PROP_TOTAL_UNREAD:
		g_value_set_uint(value, lattice_room_list_model_get_total_unread(LATTICE_ROOM_LIST_MODEL(object)));
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_room_list_model_class_init(
	LatticeRoomListModelClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_room_list_model_finalize;
	G_OBJECT_CLASS(klass)->get_property = lattice_room_list_model_get_property;
	/**
	 * LatticeRoomListModel:total-unread:
	 *
	 * Unread notifications over every room, whatever the filters show
	 * (lattice_room_list_model_get_total_unread()).  Notified when the
	 * total changes, for a count outside the list (the tray icon).
	 */
	props[PROP_TOTAL_UNREAD] = g_param_spec_uint("total-unread", NULL, NULL, 0, G_MAXUINT, 0,
	                                             G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
	g_object_class_install_properties(G_OBJECT_CLASS(klass), N_PROPS, props);
	/**
	 * LatticeRoomListModel::groups-changed:
	 * @self: the model
	 *
	 * The groups changed: their order, or a group of the user's appeared
	 * or went (lattice_room_list_model_list_groups()).  The rooms that
	 * moved are reported by items-changed as usual.
	 */
	signals[SIGNAL_GROUPS_CHANGED] = g_signal_new("groups-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                              0, NULL, NULL, NULL, G_TYPE_NONE, 0);
	/**
	 * LatticeRoomListModel::spaces-changed:
	 * @self: the model
	 *
	 * A space came, went or changed (its name, its picture), or a room
	 * was put into a space or taken out.  The list hides spaces under
	 * every filter but one, so #GListModel::items-changed does not tell:
	 * what draws lattice_room_list_model_list_spaces() follows this.
	 */
	signals[SIGNAL_SPACES_CHANGED] = g_signal_new("spaces-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                              0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
lattice_room_list_model_init(
	LatticeRoomListModel *self
){
	self->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->nested = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
	self->folders = g_ptr_array_new_with_free_func(g_object_unref);
	self->items = g_ptr_array_new_with_free_func(g_object_unref);
	self->dirty = g_hash_table_new(g_direct_hash, g_direct_equal);
	self->filter = LATTICE_ROOM_FILTER_ALL;
	self->order = lattice_room_group_normalize_order(NULL);
	self->groups = g_ptr_array_new_with_free_func(g_free);
	self->group_index = g_hash_table_new(g_str_hash, g_str_equal);
	self->collapsed = g_new0(gchar *, 1);
	self->summaries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->present = g_ptr_array_new_with_free_func(g_free);
}

/* ── ordering and filtering ──────────────────────────────────────────── */

/* The index of group @id in the current groups, or G_MAXINT. */
static gint
index_of_group(
	LatticeRoomListModel *self,
	const gchar          *id
){
	gpointer value = g_hash_table_lookup(self->group_index, id);

	return value != NULL ? GPOINTER_TO_INT(value) - 1 : G_MAXINT;
}

/*
 * group_of:
 *
 * The group @item is drawn in: invitations; else the earliest group in
 * the order among the room's tags that are groups (without tags, its
 * favourite and low-priority flags); else People for a direct chat and
 * Rooms for the rest.  The id is owned by the model's groups or static.
 */
static const gchar *
group_of(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item
){
	const gchar * const *tags = lattice_room_list_item_get_tags(item);
	LatticeRoomFlags flags = lattice_room_list_item_get_flags(item);
	const gchar *best = NULL;
	gint best_index = G_MAXINT;
	guint i;

	if (flags & LATTICE_ROOM_FLAGS_SMART_FOLDER)
		return LATTICE_ROOM_GROUP_SMART_FOLDERS;
	if (flags & LATTICE_ROOM_FLAGS_INVITE)
		return LATTICE_ROOM_GROUP_INVITES;
	for (i = 0; tags != NULL && tags[i] != NULL; i++)
	{
		gint at;

		if (lattice_room_group_kind_for_id(tags[i]) == LATTICE_ROOM_GROUP_KIND_ROOMS ||
		    lattice_room_group_kind_for_id(tags[i]) == LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS ||
		    strcmp(tags[i], LATTICE_ROOM_GROUP_PEOPLE) == 0 || !lattice_room_group_id_is_valid(tags[i]))
			continue;
		at = index_of_group(self, tags[i]);
		if (best == NULL || at < best_index)
		{
			best = (at != G_MAXINT) ? g_ptr_array_index(self->groups, at) : NULL;
			best_index = at;
		}
	}
	if (best != NULL)
		return best;
	if (tags == NULL && (flags & LATTICE_ROOM_FLAGS_FAVOURITE))
		return LATTICE_ROOM_GROUP_FAVOURITES;
	if (tags == NULL && (flags & LATTICE_ROOM_FLAGS_LOW_PRIORITY))
		return LATTICE_ROOM_GROUP_LOW_PRIORITY;
	return (flags & LATTICE_ROOM_FLAGS_DM) ? LATTICE_ROOM_GROUP_PEOPLE : LATTICE_ROOM_GROUP_ROOMS;
}

/*
 * The group each row was last announced in.  Items change in place before
 * the list reports them, so the sections (lattice_room_list_model_get_section())
 * are read from this, set for the rows of each items-changed just before
 * it is emitted (on_reported()): a list widget must never see a section
 * change under a row it was not told about (GtkListView loses track of its
 * headers and crashes).  A change of the groups themselves refreshes every
 * row before ::groups-changed, which frontends answer by redrawing every
 * header (GtkSectionModel::sections-changed).
 */
static GQuark
shown_group_quark(void)
{
	static GQuark quark = 0;

	if (quark == 0)
		quark = g_quark_from_static_string("lattice-room-list-shown-group");
	return quark;
}

/* Records @item's current group as the one it is shown in. */
static void
show_group(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item
){
	g_object_set_qdata_full(G_OBJECT(item), shown_group_quark(), g_strdup(group_of(self, item)), g_free);
}

/* The group @item was last announced in (its current one if never). */
static const gchar *
shown_group(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item
){
	const gchar *group = g_object_get_qdata(G_OBJECT(item), shown_group_quark());

	return group != NULL ? group : group_of(self, item);
}

/* lattice_list_diff_apply(): rows about to be announced take their groups. */
static void
on_reported(
	GListModel *model,
	GPtrArray  *items,
	guint       position,
	guint       n,
	gpointer    user_data
){
	guint i;

	(void)user_data;
	for (i = position; i < position + n && i < items->len; i++)
		show_group(LATTICE_ROOM_LIST_MODEL(model), items->pdata[i]);
}

/* g_ptr_array_sort() on strings */
static gint
compare_strings(
	gconstpointer a,
	gconstpointer b
){
	return strcmp(*(const gchar * const *)a, *(const gchar * const *)b);
}

/*
 * update_groups:
 *
 * The groups the list draws, in order: the smart folders, invitations,
 * the user's order,
 * and, before Rooms, the u.* tags rooms carry that the order lacks (a
 * group made on another device before its order arrived), by name.
 * Returns whether they changed.
 */
static gboolean
update_groups(
	LatticeRoomListModel *self
){
	g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) extra = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GHashTable) known = g_hash_table_new(g_str_hash, g_str_equal);
	GHashTableIter it;
	gpointer value;
	gboolean changed;
	guint i;

	for (i = 0; self->order[i] != NULL; i++)
		g_hash_table_add(known, self->order[i]);
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		const gchar * const *tags = lattice_room_list_item_get_tags(value);
		guint j;

		for (j = 0; tags != NULL && tags[j] != NULL; j++)
			if (lattice_room_group_kind_for_id(tags[j]) == LATTICE_ROOM_GROUP_KIND_CUSTOM &&
			    lattice_room_group_id_is_valid(tags[j]) && !g_hash_table_contains(known, tags[j]) &&
			    extra->len < LATTICE_ROOM_GROUP_MAX_GROUPS)
			{
				g_ptr_array_add(extra, g_strdup(tags[j]));
				g_hash_table_add(known, g_ptr_array_index(extra, extra->len - 1));
			}
	}
	g_ptr_array_sort(extra, compare_strings);
	g_ptr_array_add(next, g_strdup(LATTICE_ROOM_GROUP_SMART_FOLDERS));
	g_ptr_array_add(next, g_strdup(LATTICE_ROOM_GROUP_INVITES));
	for (i = 0; self->order[i] != NULL; i++)
	{
		if (strcmp(self->order[i], LATTICE_ROOM_GROUP_ROOMS) == 0)
		{
			guint j;

			for (j = 0; j < extra->len; j++)
				g_ptr_array_add(next, g_strdup(g_ptr_array_index(extra, j)));
		}
		g_ptr_array_add(next, g_strdup(self->order[i]));
	}
	changed = next->len != self->groups->len;
	for (i = 0; !changed && i < next->len; i++)
		changed = strcmp(g_ptr_array_index(next, i), g_ptr_array_index(self->groups, i)) != 0;
	if (!changed)
		return FALSE;
	g_hash_table_remove_all(self->group_index);
	g_ptr_array_unref(self->groups);
	self->groups = g_steal_pointer(&next);
	for (i = 0; i < self->groups->len; i++)
		g_hash_table_insert(self->group_index, g_ptr_array_index(self->groups, i), GINT_TO_POINTER((gint)i + 1));
	return TRUE;
}

static gint
compare_rooms(
	gconstpointer pa,
	gconstpointer pb,
	gpointer      user_data
){
	LatticeRoomListModel *self = user_data;
	LatticeRoomListItem *a;
	LatticeRoomListItem *b;
	gint64 ta;
	gint64 tb;
	gint ga;
	gint gb;
	gint c;

	a = *(LatticeRoomListItem * const *)pa;
	b = *(LatticeRoomListItem * const *)pb;
	ga = index_of_group(self, group_of(self, a));
	gb = index_of_group(self, group_of(self, b));
	if (ga != gb)
		return (ga < gb) ? -1 : 1;
	/* smart folders keep the user's order */
	if ((lattice_room_list_item_get_flags(a) & LATTICE_ROOM_FLAGS_SMART_FOLDER) &&
	    (lattice_room_list_item_get_flags(b) & LATTICE_ROOM_FLAGS_SMART_FOLDER))
	{
		guint ia = 0;
		guint ib = 0;

		g_ptr_array_find(self->folders, a, &ia);
		g_ptr_array_find(self->folders, b, &ib);
		if (ia != ib)
			return (ia < ib) ? -1 : 1;
	}
	ta = lattice_room_list_item_get_last_activity(a);
	tb = lattice_room_list_item_get_last_activity(b);
	if (ta != tb)
		return (ta > tb) ? -1 : 1;
	c = strcmp(lattice_room_list_item_get_sort_name(a), lattice_room_list_item_get_sort_name(b));
	if (c != 0)
		return c;
	return strcmp(lattice_room_list_item_get_room_id(a), lattice_room_list_item_get_room_id(b));
}

/* How deep nested spaces are followed (a deep chain stops here). */
#define LATTICE_SPACE_MAX_DEPTH (8)

/* Forgets what nested_spaces() worked out: a room, a space or its parents changed. */
static void
forget_nesting(
	LatticeRoomListModel *self
){
	g_clear_pointer(&self->sub_spaces, g_hash_table_unref);
	g_hash_table_remove_all(self->nested);
}

/*
 * index_sub_spaces:
 *
 * The space links turned round once: a space's id to the ids of the
 * spaces that name it as a parent.  Spaces the account is only invited
 * to are left out: what they claim comes unsigned from whoever sent the
 * invitation, and must not decide where joined rooms are shown (nor
 * give a stranger a graph to be walked).
 */
static void
index_sub_spaces(
	LatticeRoomListModel *self
){
	GHashTableIter it;
	gpointer value;

	self->sub_spaces = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_ptr_array_unref);
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(value);
		const gchar * const *parents;
		guint i;

		if (!(flags & LATTICE_ROOM_FLAGS_SPACE) || (flags & LATTICE_ROOM_FLAGS_INVITE))
			continue;
		parents = lattice_room_list_item_get_spaces(value);
		for (i = 0; parents != NULL && parents[i] != NULL; i++)
		{
			GPtrArray *children = g_hash_table_lookup(self->sub_spaces, parents[i]);

			if (children == NULL)
			{
				children = g_ptr_array_new_with_free_func(g_free);
				g_hash_table_insert(self->sub_spaces, g_strdup(parents[i]), children);
			}
			g_ptr_array_add(children, g_strdup(lattice_room_list_item_get_room_id(value)));
		}
	}
}

/*
 * nested_spaces:
 *
 * The set of @space_id and the spaces below it, at most
 * LATTICE_SPACE_MAX_DEPTH levels down.  Walked breadth first, every
 * space once, so the cost is the number of links however the spaces are
 * nested (they may name each other in cycles).  Kept until a room
 * changes: frontends ask for every space's badge on every redraw.
 */
static GHashTable *
nested_spaces(
	LatticeRoomListModel *self,
	const gchar          *space_id
){
	g_autoptr(GPtrArray) queue = NULL;
	GHashTable *set;
	guint level_end;
	guint depth;
	guint i;

	set = g_hash_table_lookup(self->nested, space_id);
	if (set != NULL)
		return set;
	if (self->sub_spaces == NULL)
		index_sub_spaces(self);
	set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	queue = g_ptr_array_new(); /* the set's own strings */
	g_hash_table_add(set, g_strdup(space_id));
	g_ptr_array_add(queue, (gpointer)space_id);
	i = 0;
	for (depth = 0; depth < LATTICE_SPACE_MAX_DEPTH && i < queue->len; depth++)
	{
		for (level_end = queue->len; i < level_end; i++)
		{
			GPtrArray *children = g_hash_table_lookup(self->sub_spaces, queue->pdata[i]);
			guint j;

			for (j = 0; children != NULL && j < children->len; j++)
			{
				if (!g_hash_table_contains(set, children->pdata[j]))
				{
					g_hash_table_add(set, g_strdup(children->pdata[j]));
					g_ptr_array_add(queue, children->pdata[j]);
				}
			}
		}
	}
	g_hash_table_insert(self->nested, g_strdup(space_id), set);
	return set;
}

/*
 * in_space_nested:
 *
 * Whether @item belongs to @space_id directly, or through spaces it is in
 * that belong to @space_id themselves (sub-spaces), up to
 * LATTICE_SPACE_MAX_DEPTH levels.  Only spaces the account has joined are
 * followed, so a stranger's space cannot pull rooms in.
 */
static gboolean
in_space_nested(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item,
	const gchar          *space_id
){
	const gchar * const *spaces;
	GHashTable *set;
	guint i;

	spaces = lattice_room_list_item_get_spaces(item);
	if (space_id == NULL || spaces == NULL || spaces[0] == NULL)
		return FALSE;
	set = nested_spaces(self, space_id);
	for (i = 0; spaces[i] != NULL; i++)
		if (g_hash_table_contains(set, spaces[i]))
			return TRUE;
	return FALSE;
}

static gboolean
matches(
	LatticeRoomListModel *self,
	LatticeRoomListItem  *item
){
	LatticeRoomFlags flags;

	flags = lattice_room_list_item_get_flags(item);
	/* a smart folder: every room's, so no space narrows it; only "all",
	 * or "unread" while it has new matches, and searching by its name */
	if (flags & LATTICE_ROOM_FLAGS_SMART_FOLDER)
	{
		if (self->filter != LATTICE_ROOM_FILTER_ALL &&
		    !(self->filter == LATTICE_ROOM_FILTER_UNREAD && lattice_room_list_item_get_unread_count(item) > 0))
			return FALSE;
		return self->filter_text == NULL ||
		       strstr(lattice_room_list_item_get_search_key(item), self->filter_text) != NULL;
	}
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
		if (!lattice_room_list_item_get_unread(item) || (flags & LATTICE_ROOM_FLAGS_SPACE))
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
	if (self->space != NULL && !in_space_nested(self, item, self->space))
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
	gboolean groups_changed;
	gboolean rooms_done;
	gboolean folding;
	GString *signature;
	guint i;

	groups_changed = update_groups(self);
	/* collapsing folds rooms away unless a search is typed */
	folding = self->filter_text == NULL && self->collapsed[0] != NULL;
	g_hash_table_remove_all(self->summaries);
	next = g_ptr_array_new_with_free_func(g_object_unref);
	g_hash_table_iter_init(&it, self->rooms);
	rooms_done = FALSE;
	for (i = 0; ; )
	{
		const gchar *group;
		guint *sums;

		/* every room, then every smart folder */
		if (rooms_done || !g_hash_table_iter_next(&it, NULL, &value))
		{
			rooms_done = TRUE;
			if (i >= self->folders->len)
				break;
			value = g_ptr_array_index(self->folders, i++);
		}
		if (!matches(self, value))
			continue;
		group = group_of(self, value);
		sums = g_hash_table_lookup(self->summaries, group);
		if (sums == NULL)
		{
			sums = g_new0(guint, 3);
			g_hash_table_insert(self->summaries, g_strdup(group), sums);
		}
		sums[0]++;
		if (lattice_room_list_item_get_unread(value))
			sums[1]++;
		sums[2] += lattice_room_list_item_get_highlight_count(value);
		if (folding && g_strv_contains((const gchar * const *)self->collapsed, group))
			continue;
		g_ptr_array_add(next, g_object_ref(value));
	}
	/* the groups with rooms, in order, and what their headers show */
	g_ptr_array_set_size(self->present, 0);
	signature = g_string_new(NULL);
	for (i = 0; i < self->groups->len; i++)
	{
		const gchar *id = g_ptr_array_index(self->groups, i);
		guint *sums = g_hash_table_lookup(self->summaries, id);

		if (sums == NULL)
			continue;
		g_ptr_array_add(self->present, g_strdup(id));
		if (folding && g_strv_contains((const gchar * const *)self->collapsed, id))
			g_string_append_printf(signature, "%s:%u:%u:%u|", id, sums[0], sums[1], sums[2]);
		else
			g_string_append_printf(signature, "%s|", id);
	}
	if (g_strcmp0(signature->str, self->signature) != 0)
	{
		g_free(self->signature);
		self->signature = g_string_free(signature, FALSE);
		groups_changed = TRUE;
	}
	else
		g_string_free(signature, TRUE);
	g_ptr_array_sort_with_data(next, compare_rooms, self);
	lattice_list_diff_apply(G_LIST_MODEL(self), &self->items, next, self->dirty, on_reported, NULL);
	g_hash_table_remove_all(self->dirty);
	if (groups_changed)
	{
		/* every header is redrawn: rows a new group order moved to
		 * another group without moving them take it now */
		for (i = 0; i < self->items->len; i++)
			show_group(self, self->items->pdata[i]);
		g_signal_emit(self, signals[SIGNAL_GROUPS_CHANGED], 0);
	}
	/* a room the filters hide changes the total and no row */
	{
		guint total = lattice_room_list_model_get_total_unread(self);

		if (total != self->total_unread)
		{
			self->total_unread = total;
			g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TOTAL_UNREAD]);
		}
	}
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

/* Whether two lists of ids, either NULL for none, are the same. */
static gboolean
same_strv(
	const gchar * const *a,
	const gchar * const *b
){
	static const gchar * const none[] = { NULL };

	return g_strv_equal(a != NULL ? a : none, b != NULL ? b : none);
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
	g_auto(GStrv) before = NULL;
	const gchar * const *after;
	gboolean spaces;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	g_return_if_fail(data != NULL && data->room_id != NULL);
	item = g_hash_table_lookup(self->rooms, data->room_id);
	spaces = item != NULL && (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE);
	before = item != NULL ? g_strdupv((gchar **)lattice_room_list_item_get_spaces(item)) : NULL;
	if (item == NULL)
	{
		item = lattice_room_list_item_new_from_data(data);
		g_hash_table_insert(self->rooms, g_strdup(data->room_id), item);
	}
	else if (lattice_room_list_item_update(item, data))
		g_hash_table_add(self->dirty, item);
	else
		return;
	forget_nesting(self);
	rebuild(self);
	observe(self, LATTICE_ROOM_LIST_OP_UPDATE, data->room_id);
	/* the list itself says nothing about a space it hides */
	after = lattice_room_list_item_get_spaces(item);
	if (spaces || (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE) ||
	    !same_strv((const gchar * const *)before, after))
		g_signal_emit(self, signals[SIGNAL_SPACES_CHANGED], 0);
}

/**
 * lattice_room_list_model_set_presence:
 * @self: a #LatticeRoomListModel
 * @room_id: a direct chat
 * @presence: the other person's presence
 * @status: (nullable): their status message
 *
 * Shows a direct chat partner's presence on the room's row (the bridge
 * calls it when presence arrives).  Changes nothing in the list's order.
 *
 * Returns: %FALSE if the room is not in the list
 */
gboolean
lattice_room_list_model_set_presence(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	LatticePresence       presence,
	const gchar          *status
){
	LatticeRoomListItem *item;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	item = room_id != NULL ? g_hash_table_lookup(self->rooms, room_id) : NULL;
	if (item == NULL)
		return FALSE;
	if (lattice_room_list_item_set_presence_internal(item, presence, status))
		observe(self, LATTICE_ROOM_LIST_OP_UPDATE, room_id);
	return TRUE;
}

/**
 * lattice_room_list_model_set_ai_mark:
 * @self: a #LatticeRoomListModel
 * @room_id: a room id
 * @mark: (nullable): the AI triage mark ("reply", "spam", "reply,spam"),
 *   or %NULL to clear it
 *
 * Marks a room with what AI notification triage made of its latest
 * notified message.  The mark clears itself when the room is read.
 *
 * Returns: %FALSE if the room is not in the list
 */
gboolean
lattice_room_list_model_set_ai_mark(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	const gchar          *mark
){
	LatticeRoomListItem *item;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	item = room_id != NULL ? g_hash_table_lookup(self->rooms, room_id) : NULL;
	if (item == NULL)
		return FALSE;
	if (lattice_room_list_item_set_ai_mark_internal(item, mark))
	{
		g_hash_table_add(self->dirty, item);
		rebuild(self);
	}
	return TRUE;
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
	LatticeRoomListItem *item;
	const gchar * const *in;
	gboolean spaces;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	item = room_id != NULL ? g_hash_table_lookup(self->rooms, room_id) : NULL;
	if (item == NULL)
		return FALSE;
	in = lattice_room_list_item_get_spaces(item);
	spaces = (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_SPACE) || (in != NULL && in[0] != NULL);
	g_hash_table_remove(self->rooms, room_id);
	forget_nesting(self);
	rebuild(self);
	observe(self, LATTICE_ROOM_LIST_OP_REMOVE, room_id);
	if (spaces)
		g_signal_emit(self, signals[SIGNAL_SPACES_CHANGED], 0);
	return TRUE;
}

/**
 * lattice_room_list_model_set_smart_folders:
 * @self: a #LatticeRoomListModel
 * @folders: (element-type LatticeRoomData) (nullable): the smart folders'
 *   rows, in the user's order: each room id is
 *   %LATTICE_SMART_FOLDER_ID_PREFIX and the folder's id, with its name and
 *   unread count (new matches)
 *
 * Replaces the smart folders' rows (#LatticeSmartFolders keeps them up to
 * date in lattice_app_get_rooms()).  They are drawn first, in the group
 * %LATTICE_ROOM_GROUP_SMART_FOLDERS, which collapses like any other.
 * Rows whose id lacks the prefix, and duplicates, are skipped; the
 * rows' flags are %LATTICE_ROOM_FLAGS_SMART_FOLDER only.  Their counts
 * are not the rooms' (lattice_room_list_model_get_total_unread()).
 *
 * |[<!-- language="C" -->
 * g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_room_data_free);
 * LatticeRoomData *row = lattice_room_data_new("folder:photos", "Photos");
 *
 * lattice_room_data_set_counts(row, 3, 0);
 * g_ptr_array_add(rows, row);
 * lattice_room_list_model_set_smart_folders(rooms, rows);
 * ]|
 */
void
lattice_room_list_model_set_smart_folders(
	LatticeRoomListModel *self,
	GPtrArray            *folders
){
	g_autoptr(GPtrArray) next = NULL;
	gboolean changed;
	guint i;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	next = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; folders != NULL && i < folders->len && next->len < 64; i++)
	{
		const LatticeRoomData *data = g_ptr_array_index(folders, i);
		g_autoptr(LatticeRoomData) copy = NULL;
		LatticeRoomListItem *item = NULL;
		gboolean seen = FALSE;
		guint j;

		if (data == NULL || data->room_id == NULL || !g_str_has_prefix(data->room_id, LATTICE_SMART_FOLDER_ID_PREFIX) ||
		    data->room_id[strlen(LATTICE_SMART_FOLDER_ID_PREFIX)] == '\0')
			continue;
		for (j = 0; j < next->len && !seen; j++)
			seen = strcmp(lattice_room_list_item_get_room_id(g_ptr_array_index(next, j)), data->room_id) == 0;
		if (seen)
			continue;
		/* a row the list shows already is updated in place */
		copy = lattice_room_data_copy(data);
		copy->flags = LATTICE_ROOM_FLAGS_SMART_FOLDER;
		g_clear_pointer(&copy->tags, g_strfreev);
		g_clear_pointer(&copy->spaces, g_strfreev);
		for (j = 0; j < self->folders->len && item == NULL; j++)
			if (strcmp(lattice_room_list_item_get_room_id(g_ptr_array_index(self->folders, j)), data->room_id) == 0)
				item = g_ptr_array_index(self->folders, j);
		if (item != NULL)
		{
			if (lattice_room_list_item_update(item, copy))
				g_hash_table_add(self->dirty, item);
			g_ptr_array_add(next, g_object_ref(item));
		}
		else
			g_ptr_array_add(next, lattice_room_list_item_new_from_data(copy));
	}
	changed = next->len != self->folders->len || g_hash_table_size(self->dirty) > 0;
	for (i = 0; !changed && i < next->len; i++)
		changed = g_ptr_array_index(next, i) != g_ptr_array_index(self->folders, i);
	g_ptr_array_unref(self->folders);
	self->folders = g_steal_pointer(&next);
	if (changed)
		rebuild(self);
}

/**
 * lattice_room_list_model_get_n_smart_folders:
 * @self: a #LatticeRoomListModel
 *
 * Returns: the smart folders' rows (lattice_room_list_model_set_smart_folders()),
 *   shown or filtered out
 */
guint
lattice_room_list_model_get_n_smart_folders(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), 0);
	return self->folders->len;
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
 * Spaces themselves are left out, as lattice_app_mark_all_read() leaves
 * them out: the rooms in them count.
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

		/* a space (or an invitation to one) is not among all rooms: a
		 * count of its own could be neither found nor marked read */
		if (lattice_room_list_item_get_flags(value) & LATTICE_ROOM_FLAGS_SPACE)
			continue;
		n = lattice_room_list_item_get_unread_count(value);
		total = (total > G_MAXUINT - n) ? G_MAXUINT : total + n;
	}
	return total;
}

/**
 * lattice_room_list_model_room_in_space:
 * @self: a #LatticeRoomListModel
 * @room_id: a room id
 * @space_id: a space's room id
 *
 * Whether @room_id is in @space_id directly or through one of its
 * sub-spaces (as the space filter applies it).
 *
 * Returns: %TRUE if the room is in the space
 */
gboolean
lattice_room_list_model_room_in_space(
	LatticeRoomListModel *self,
	const gchar          *room_id,
	const gchar          *space_id
){
	LatticeRoomListItem *item;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	if (room_id == NULL || space_id == NULL)
		return FALSE;
	item = g_hash_table_lookup(self->rooms, room_id);
	return item != NULL && in_space_nested(self, item, space_id);
}

static gint
compare_spaces(
	gconstpointer pa,
	gconstpointer pb
){
	LatticeRoomListItem *a;
	LatticeRoomListItem *b;
	gint c;

	a = *(LatticeRoomListItem * const *)pa;
	b = *(LatticeRoomListItem * const *)pb;
	c = strcmp(lattice_room_list_item_get_sort_name(a), lattice_room_list_item_get_sort_name(b));
	return (c != 0) ? c : strcmp(lattice_room_list_item_get_room_id(a), lattice_room_list_item_get_room_id(b));
}

/**
 * lattice_room_list_model_list_spaces:
 * @self: a #LatticeRoomListModel
 *
 * The joined spaces (filters ignored, invitations left out), sorted by
 * name: what a spaces sidebar or switcher offers.  A snapshot: call again
 * on #GListModel::items-changed.
 *
 * Returns: (transfer full): a #GListModel of #LatticeRoomListItem
 */
GListModel *
lattice_room_list_model_list_spaces(
	LatticeRoomListModel *self
){
	g_autoptr(GPtrArray) spaces = NULL;
	GListStore *store;
	GHashTableIter it;
	gpointer value;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	spaces = g_ptr_array_new();
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(value);

		if ((flags & LATTICE_ROOM_FLAGS_SPACE) && !(flags & LATTICE_ROOM_FLAGS_INVITE))
			g_ptr_array_add(spaces, value);
	}
	g_ptr_array_sort(spaces, compare_spaces);
	store = g_list_store_new(LATTICE_TYPE_ROOM_LIST_ITEM);
	for (i = 0; i < spaces->len; i++)
		g_list_store_append(store, spaces->pdata[i]);
	return G_LIST_MODEL(store);
}

/**
 * lattice_room_list_model_get_space_unread:
 * @self: a #LatticeRoomListModel
 * @space_id: (nullable): a space's room id, or %NULL for every room
 *
 * Unread notifications over the rooms of @space_id (nested spaces
 * included, the spaces themselves not counted), for a sidebar badge.
 *
 * Returns: the unread total
 */
guint
lattice_room_list_model_get_space_unread(
	LatticeRoomListModel *self,
	const gchar          *space_id
){
	GHashTableIter it;
	gpointer value;
	guint total;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), 0);
	if (space_id == NULL)
		return lattice_room_list_model_get_total_unread(self);
	total = 0;
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
	{
		guint n;

		if ((lattice_room_list_item_get_flags(value) & LATTICE_ROOM_FLAGS_SPACE) ||
		    !in_space_nested(self, value, space_id))
			continue;
		n = lattice_room_list_item_get_unread_count(value);
		total = (total > G_MAXUINT - n) ? G_MAXUINT : total + n;
	}
	return total;
}

/**
 * lattice_room_list_model_list_in_space:
 * @self: a #LatticeRoomListModel
 * @space_id: a space's room id
 * @direct: only the rooms the space lists itself (no sub-space contents)
 *
 * The rooms (and sub-spaces) of a space, filters ignored, sorted by
 * name.  A snapshot.
 *
 * Returns: (transfer full): a #GListModel of #LatticeRoomListItem
 */
GListModel *
lattice_room_list_model_list_in_space(
	LatticeRoomListModel *self,
	const gchar          *space_id,
	gboolean              direct
){
	g_autoptr(GPtrArray) found = NULL;
	GListStore *store;
	GHashTableIter it;
	gpointer value;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	found = g_ptr_array_new();
	g_hash_table_iter_init(&it, self->rooms);
	while (space_id != NULL && g_hash_table_iter_next(&it, NULL, &value))
	{
		if (direct ? lattice_room_list_item_in_space(value, space_id) : in_space_nested(self, value, space_id))
			g_ptr_array_add(found, value);
	}
	g_ptr_array_sort(found, compare_spaces);
	store = g_list_store_new(LATTICE_TYPE_ROOM_LIST_ITEM);
	for (i = 0; i < found->len; i++)
		g_list_store_append(store, found->pdata[i]);
	return G_LIST_MODEL(store);
}

/**
 * lattice_room_list_model_list_rooms:
 * @self: a #LatticeRoomListModel
 *
 * Every room the list holds, filters ignored, sorted by name (pickers
 * such as "add a room to this space").  A snapshot.
 *
 * Returns: (transfer full): a #GListModel of #LatticeRoomListItem
 */
GListModel *
lattice_room_list_model_list_rooms(
	LatticeRoomListModel *self
){
	g_autoptr(GPtrArray) found = NULL;
	GListStore *store;
	GHashTableIter it;
	gpointer value;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	found = g_ptr_array_new();
	g_hash_table_iter_init(&it, self->rooms);
	while (g_hash_table_iter_next(&it, NULL, &value))
		g_ptr_array_add(found, value);
	g_ptr_array_sort(found, compare_spaces);
	store = g_list_store_new(LATTICE_TYPE_ROOM_LIST_ITEM);
	for (i = 0; i < found->len; i++)
		g_list_store_append(store, found->pdata[i]);
	return G_LIST_MODEL(store);
}

/* ── groups ──────────────────────────────────────────────────────────── */

/**
 * lattice_room_list_model_set_group_order:
 * @self: a #LatticeRoomListModel
 * @order: (array zero-terminated=1) (nullable): group ids in the order
 *   the user wants (untrusted: lattice_room_group_normalize_order())
 *
 * Sets the order of the groups and re-sorts the list.
 */
void
lattice_room_list_model_set_group_order(
	LatticeRoomListModel *self,
	const gchar * const  *order
){
	gchar **next;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	next = lattice_room_group_normalize_order(order);
	if (g_strv_equal((const gchar * const *)next, (const gchar * const *)self->order))
	{
		g_strfreev(next);
		return;
	}
	g_strfreev(self->order);
	self->order = next;
	rebuild(self);
	observe(self, LATTICE_ROOM_LIST_OP_GROUPS, NULL);
}

/**
 * lattice_room_list_model_get_group_order:
 * @self: a #LatticeRoomListModel
 *
 * Returns: (transfer none) (array zero-terminated=1): the order of the
 *   groups (normalized; invitations, always first, are not in it)
 */
const gchar * const *
lattice_room_list_model_get_group_order(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	return (const gchar * const *)self->order;
}

/**
 * lattice_room_list_model_list_groups:
 * @self: a #LatticeRoomListModel
 *
 * Every group a room can be moved to, in the list's order: the order,
 * and the user's groups rooms carry that it lacks.  Invitations are not
 * one (an invitation is accepted or declined, not moved), nor are the
 * smart folders (they hold no rooms).
 *
 * Returns: (transfer full): a #GListModel of #LatticeRoomGroup
 */
GListModel *
lattice_room_list_model_list_groups(
	LatticeRoomListModel *self
){
	GListStore *store;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	store = g_list_store_new(LATTICE_TYPE_ROOM_GROUP);
	for (i = 0; i < self->groups->len; i++)
	{
		const gchar *id = g_ptr_array_index(self->groups, i);
		g_autoptr(LatticeRoomGroup) group = NULL;

		if (strcmp(id, LATTICE_ROOM_GROUP_INVITES) == 0 || strcmp(id, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
			continue;
		group = lattice_room_group_new(id);
		g_list_store_append(store, group);
	}
	return G_LIST_MODEL(store);
}

/**
 * lattice_room_list_model_get_group_id:
 * @self: a #LatticeRoomListModel
 * @room_id: a room id
 *
 * Returns: (transfer none) (nullable): the id of the group the room is
 *   drawn in, or %NULL for a room the list does not know
 */
const gchar *
lattice_room_list_model_get_group_id(
	LatticeRoomListModel *self,
	const gchar          *room_id
){
	LatticeRoomListItem *item;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	item = lattice_room_list_model_lookup(self, room_id);
	return item != NULL ? group_of(self, item) : NULL;
}

/**
 * lattice_room_list_model_get_section:
 * @self: a #LatticeRoomListModel
 * @position: a position in the list
 * @out_start: (out) (optional): the first position of its group
 * @out_end: (out) (optional): the position after its group's last
 *
 * The group the row at @position belongs to, and where the group starts
 * and ends in the list as shown: where a frontend draws its header (GTK
 * through #GtkSectionModel).  Groups are read as items-changed last
 * announced them (or #LatticeRoomListModel::groups-changed), so a row's
 * section never changes without a signal covering it.  Past the end,
 * both are the length.
 *
 * Returns: (transfer none) (nullable): the group's id, or %NULL past the
 *   end
 */
const gchar *
lattice_room_list_model_get_section(
	LatticeRoomListModel *self,
	guint                 position,
	guint                *out_start,
	guint                *out_end
){
	const gchar *group;
	guint start;
	guint end;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	if (position >= self->items->len)
	{
		if (out_start != NULL)
			*out_start = self->items->len;
		if (out_end != NULL)
			*out_end = self->items->len;
		return NULL;
	}
	/* the groups as announced, not as the items read now (shown_group()) */
	group = shown_group(self, g_ptr_array_index(self->items, position));
	start = position;
	while (start > 0 && g_strcmp0(shown_group(self, g_ptr_array_index(self->items, start - 1)), group) == 0)
		start--;
	end = position + 1;
	while (end < self->items->len && g_strcmp0(shown_group(self, g_ptr_array_index(self->items, end)), group) == 0)
		end++;
	if (out_start != NULL)
		*out_start = start;
	if (out_end != NULL)
		*out_end = end;
	return group;
}

/* ── collapsing ──────────────────────────────────────────────────────── */

/**
 * lattice_room_list_model_set_collapsed_groups:
 * @self: a #LatticeRoomListModel
 * @ids: (array zero-terminated=1) (nullable): the groups to collapse
 *   (untrusted: ids that are no group are dropped, at most
 *   %LATTICE_ROOM_GROUP_MAX_GROUPS kept)
 *
 * Collapses these groups and expands every other: a collapsed group's
 * rooms leave the list (unless a search is typed) and the group is
 * summed up instead (lattice_room_list_model_get_group_summary()).
 */
void
lattice_room_list_model_set_collapsed_groups(
	LatticeRoomListModel *self,
	const gchar * const  *ids
){
	g_autoptr(GPtrArray) kept = g_ptr_array_new_with_free_func(g_free);
	guint i;

	g_return_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self));
	for (i = 0; ids != NULL && ids[i] != NULL && kept->len < LATTICE_ROOM_GROUP_MAX_GROUPS; i++)
	{
		guint j;
		gboolean seen = FALSE;

		if (!lattice_room_group_id_is_valid(ids[i]))
			continue;
		for (j = 0; j < kept->len && !seen; j++)
			seen = strcmp(g_ptr_array_index(kept, j), ids[i]) == 0;
		if (!seen)
			g_ptr_array_add(kept, g_strdup(ids[i]));
	}
	g_ptr_array_sort(kept, compare_strings);
	g_ptr_array_add(kept, NULL);
	if (g_strv_equal((const gchar * const *)kept->pdata, (const gchar * const *)self->collapsed))
		return;
	g_strfreev(self->collapsed);
	self->collapsed = (gchar **)g_ptr_array_steal(kept, NULL);
	rebuild(self);
	observe(self, LATTICE_ROOM_LIST_OP_GROUPS, NULL);
}

/**
 * lattice_room_list_model_get_collapsed_groups:
 * @self: a #LatticeRoomListModel
 *
 * Returns: (transfer none) (array zero-terminated=1): the collapsed
 *   groups, sorted
 */
const gchar * const *
lattice_room_list_model_get_collapsed_groups(
	LatticeRoomListModel *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	return (const gchar * const *)self->collapsed;
}

/**
 * lattice_room_list_model_get_group_collapsed:
 * @self: a #LatticeRoomListModel
 * @group_id: a group
 *
 * Returns: whether @group_id is collapsed (its rooms folded away when no
 *   search is typed)
 */
gboolean
lattice_room_list_model_get_group_collapsed(
	LatticeRoomListModel *self,
	const gchar          *group_id
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	return group_id != NULL && g_strv_contains((const gchar * const *)self->collapsed, group_id);
}

/**
 * lattice_room_list_model_get_group_folded:
 * @self: a #LatticeRoomListModel
 * @group_id: a group
 *
 * Returns: whether @group_id's rooms are folded away right now: it is
 *   collapsed and no search is typed
 */
gboolean
lattice_room_list_model_get_group_folded(
	LatticeRoomListModel *self,
	const gchar          *group_id
){
	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	return self->filter_text == NULL && lattice_room_list_model_get_group_collapsed(self, group_id);
}

/**
 * lattice_room_list_model_get_group_summary:
 * @self: a #LatticeRoomListModel
 * @group_id: a group
 * @out_rooms: (out) (optional): its rooms (that the filters show)
 * @out_unread: (out) (optional): how many of them have something unread,
 *   whether or not it notifies (lattice_room_list_item_get_unread())
 * @out_highlights: (out) (optional): mentions over all of them
 *
 * What a collapsed group's row says.  Collapse does not count: these are
 * the rooms the group has whether folded or not.
 *
 * Returns: whether the group has any room
 */
gboolean
lattice_room_list_model_get_group_summary(
	LatticeRoomListModel *self,
	const gchar          *group_id,
	guint                *out_rooms,
	guint                *out_unread,
	guint                *out_highlights
){
	guint *sums;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), FALSE);
	sums = (group_id != NULL) ? g_hash_table_lookup(self->summaries, group_id) : NULL;
	if (out_rooms != NULL)
		*out_rooms = sums != NULL ? sums[0] : 0;
	if (out_unread != NULL)
		*out_unread = sums != NULL ? sums[1] : 0;
	if (out_highlights != NULL)
		*out_highlights = sums != NULL ? sums[2] : 0;
	return sums != NULL;
}

/**
 * lattice_room_list_model_list_present_groups:
 * @self: a #LatticeRoomListModel
 *
 * The groups that have rooms (the filters apply, collapse does not), in
 * the list's order, invitations included: what a frontend draws, as
 * headers over rooms or as collapsed rows.
 *
 * Returns: (transfer full): a #GListModel of #LatticeRoomGroup
 */
GListModel *
lattice_room_list_model_list_present_groups(
	LatticeRoomListModel *self
){
	GListStore *store;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ROOM_LIST_MODEL(self), NULL);
	store = g_list_store_new(LATTICE_TYPE_ROOM_GROUP);
	for (i = 0; i < self->present->len; i++)
	{
		g_autoptr(LatticeRoomGroup) group = lattice_room_group_new(g_ptr_array_index(self->present, i));

		g_list_store_append(store, group);
	}
	return G_LIST_MODEL(store);
}
