/* lattice-lrg-sidebar-model.c - the room list as one list of rows
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeRoomListModel holds rooms; its groups are asked for separately,
 * and a folded group has no rooms in it at all.  The sidebar draws one
 * list, so this lays headings and rooms out in a row: a GListModel of
 * entries, each either a heading or a room.  It is rebuilt when the rooms
 * change and reports only the part that differs, so rows that stay keep
 * their widgets and their animations.
 */

#include "lattice-lrg-models.h"

struct _LatticeLrgSidebarEntry
{
	GObject              parent_instance;

	LatticeRoomListItem *room;        /* NULL: a heading */
	gchar               *group;
	gchar               *label;
	gboolean             folded;
	guint                unread;
	guint                highlights;
};

G_DEFINE_FINAL_TYPE(LatticeLrgSidebarEntry, lattice_lrg_sidebar_entry, G_TYPE_OBJECT)

struct _LatticeLrgSidebarModel
{
	GObject               parent_instance;

	LatticeRoomListModel *rooms;
	GPtrArray            *entries;
};

static void lattice_lrg_sidebar_model_list_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeLrgSidebarModel, lattice_lrg_sidebar_model, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, lattice_lrg_sidebar_model_list_init))

/* ── an entry ────────────────────────────────────────────────────────── */

static void
lattice_lrg_sidebar_entry_finalize(
	GObject *object
){
	LatticeLrgSidebarEntry *self = LATTICE_LRG_SIDEBAR_ENTRY(object);

	g_clear_object(&self->room);
	g_clear_pointer(&self->group, g_free);
	g_clear_pointer(&self->label, g_free);
	G_OBJECT_CLASS(lattice_lrg_sidebar_entry_parent_class)->finalize(object);
}

static void
lattice_lrg_sidebar_entry_class_init(
	LatticeLrgSidebarEntryClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_lrg_sidebar_entry_finalize;
}

static void
lattice_lrg_sidebar_entry_init(
	LatticeLrgSidebarEntry *self
){
	(void)self;
}

/* The room of a room row; NULL for a heading. */
LatticeRoomListItem *
lattice_lrg_sidebar_entry_get_room(
	LatticeLrgSidebarEntry *self
){
	return self->room;
}

const gchar *
lattice_lrg_sidebar_entry_get_group(
	LatticeLrgSidebarEntry *self
){
	return self->group;
}

/* A heading's text. */
const gchar *
lattice_lrg_sidebar_entry_get_label(
	LatticeLrgSidebarEntry *self
){
	return self->label;
}

gboolean
lattice_lrg_sidebar_entry_get_folded(
	LatticeLrgSidebarEntry *self
){
	return self->folded;
}

/* Unread messages of a group; a room's are asked of the room. */
guint
lattice_lrg_sidebar_entry_get_unread(
	LatticeLrgSidebarEntry *self,
	guint                  *highlights
){
	if (highlights != NULL)
		*highlights = self->highlights;
	return self->unread;
}

/* Whether two entries draw the same; a room item changes in place. */
static gboolean
same_entry(
	LatticeLrgSidebarEntry *a,
	LatticeLrgSidebarEntry *b
){
	return a->room == b->room && a->folded == b->folded && a->unread == b->unread &&
	       a->highlights == b->highlights && g_strcmp0(a->group, b->group) == 0 &&
	       g_strcmp0(a->label, b->label) == 0;
}

/* ── the list ────────────────────────────────────────────────────────── */

static GType
get_item_type(
	GListModel *list
){
	(void)list;
	return LATTICE_TYPE_LRG_SIDEBAR_ENTRY;
}

static guint
get_n_items(
	GListModel *list
){
	return LATTICE_LRG_SIDEBAR_MODEL(list)->entries->len;
}

static gpointer
get_item(
	GListModel *list,
	guint       position
){
	LatticeLrgSidebarModel *self = LATTICE_LRG_SIDEBAR_MODEL(list);

	return position < self->entries->len ? g_object_ref(g_ptr_array_index(self->entries, position)) : NULL;
}

static void
lattice_lrg_sidebar_model_list_init(
	GListModelInterface *iface
){
	iface->get_item_type = get_item_type;
	iface->get_n_items = get_n_items;
	iface->get_item = get_item;
}

static LatticeLrgSidebarEntry *
heading_new(
	LatticeRoomListModel *rooms,
	const gchar          *id,
	const gchar          *label
){
	LatticeLrgSidebarEntry *e = g_object_new(LATTICE_TYPE_LRG_SIDEBAR_ENTRY, NULL);

	e->group = g_strdup(id);
	e->label = g_strdup(label);
	e->folded = lattice_room_list_model_get_group_folded(rooms, id);
	(void)lattice_room_list_model_get_group_summary(rooms, id, NULL, &e->unread, &e->highlights);
	return e;
}

/*
 * build:
 *
 * Every group that has rooms, in the model's order, each followed by its
 * rooms unless it is folded.
 */
static GPtrArray *
build(
	LatticeRoomListModel *rooms
){
	GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(GListModel) groups = lattice_room_list_model_list_present_groups(rooms);
	guint n = g_list_model_get_n_items(G_LIST_MODEL(rooms));
	guint i;
	guint k;

	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);
		const gchar *id = lattice_room_group_get_id(group);

		g_ptr_array_add(out, heading_new(rooms, id, lattice_room_group_get_name(group)));
		for (k = 0; k < n; k++)
		{
			g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(G_LIST_MODEL(rooms), k);
			LatticeLrgSidebarEntry *e;

			if (g_strcmp0(lattice_room_list_model_get_group_id(rooms, lattice_room_list_item_get_room_id(item)),
			              id) != 0)
				continue;
			e = g_object_new(LATTICE_TYPE_LRG_SIDEBAR_ENTRY, NULL);
			e->room = g_steal_pointer(&item);
			e->group = g_strdup(id);
			g_ptr_array_add(out, e);
		}
	}
	return out;
}

/*
 * lattice_lrg_sidebar_model_refresh:
 *
 * Builds the rows again and reports the smallest stretch that covers what
 * changed.  Also for a room that changed in place: its row is reported
 * when the rooms model says so (on_rooms_changed()).
 */
void
lattice_lrg_sidebar_model_refresh(
	LatticeLrgSidebarModel *self
){
	g_autoptr(GPtrArray) old = self->entries;
	guint before = 0;
	guint after = 0;
	guint shorter;

	self->entries = build(self->rooms);
	shorter = MIN(old->len, self->entries->len);
	while (before < shorter && same_entry(g_ptr_array_index(old, before), g_ptr_array_index(self->entries, before)))
	{
		/* keep the entry itself, so its row stays */
		g_set_object((GObject **)&g_ptr_array_index(self->entries, before), g_ptr_array_index(old, before));
		before++;
	}
	while (after < shorter - before &&
	       same_entry(g_ptr_array_index(old, old->len - 1 - after),
	                  g_ptr_array_index(self->entries, self->entries->len - 1 - after)))
	{
		g_set_object((GObject **)&g_ptr_array_index(self->entries, self->entries->len - 1 - after),
		             g_ptr_array_index(old, old->len - 1 - after));
		after++;
	}
	if (before + after < MAX(old->len, self->entries->len))
		g_list_model_items_changed(G_LIST_MODEL(self), before, old->len - before - after,
		                           self->entries->len - before - after);
}

static void
on_rooms_changed(
	GListModel *rooms,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgSidebarModel *self = LATTICE_LRG_SIDEBAR_MODEL(user_data);
	guint i;

	lattice_lrg_sidebar_model_refresh(self);

	/* rooms that stayed in place but say something new */
	for (i = position; removed == added && i < position + added; i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);
		gint row = item != NULL
		           ? lattice_lrg_sidebar_model_find_room(self, lattice_room_list_item_get_room_id(item)) : -1;

		if (row >= 0)
			g_list_model_items_changed(G_LIST_MODEL(self), (guint)row, 1, 1);
	}
}

/* The row of a room, or -1 (hidden, or in a folded group). */
gint
lattice_lrg_sidebar_model_find_room(
	LatticeLrgSidebarModel *self,
	const gchar            *room_id
){
	guint i;

	for (i = 0; room_id != NULL && i < self->entries->len; i++)
	{
		LatticeLrgSidebarEntry *e = g_ptr_array_index(self->entries, i);

		if (e->room != NULL && g_strcmp0(lattice_room_list_item_get_room_id(e->room), room_id) == 0)
			return (gint)i;
	}
	return -1;
}

/*
 * The room @delta rooms below (or above) @room_id, stopping at the ends;
 * without a room, the first or the last.  NULL when there are none.
 */
const gchar *
lattice_lrg_sidebar_model_step(
	LatticeLrgSidebarModel *self,
	const gchar            *room_id,
	gint                    delta
){
	const gchar *found = NULL;
	gint at = lattice_lrg_sidebar_model_find_room(self, room_id);
	gint direction = delta < 0 ? -1 : 1;
	gint left = ABS(delta);

	if (at < 0)
	{
		at = delta < 0 ? (gint)self->entries->len : -1;
		left = MAX(left, 1);
	}
	else
		found = room_id;
	for (at += direction; at >= 0 && at < (gint)self->entries->len && left > 0; at += direction)
	{
		LatticeLrgSidebarEntry *e = g_ptr_array_index(self->entries, at);

		if (e->room == NULL)
			continue;
		found = lattice_room_list_item_get_room_id(e->room);
		left--;
	}
	return found;
}

static void
lattice_lrg_sidebar_model_dispose(
	GObject *object
){
	LatticeLrgSidebarModel *self = LATTICE_LRG_SIDEBAR_MODEL(object);

	if (self->rooms != NULL)
		g_signal_handlers_disconnect_by_data(self->rooms, self);
	g_clear_object(&self->rooms);
	g_clear_pointer(&self->entries, g_ptr_array_unref);
	G_OBJECT_CLASS(lattice_lrg_sidebar_model_parent_class)->dispose(object);
}

static void
lattice_lrg_sidebar_model_class_init(
	LatticeLrgSidebarModelClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_lrg_sidebar_model_dispose;
}

static void
lattice_lrg_sidebar_model_init(
	LatticeLrgSidebarModel *self
){
	self->entries = g_ptr_array_new_with_free_func(g_object_unref);
}

/* Returns: (transfer full): the rows of @rooms, following it */
LatticeLrgSidebarModel *
lattice_lrg_sidebar_model_new(
	LatticeRoomListModel *rooms
){
	LatticeLrgSidebarModel *self = g_object_new(LATTICE_TYPE_LRG_SIDEBAR_MODEL, NULL);

	self->rooms = g_object_ref(rooms);
	/* after: the model's own bookkeeping is done by then */
	g_signal_connect_after(rooms, "items-changed", G_CALLBACK(on_rooms_changed), self);
	lattice_lrg_sidebar_model_refresh(self);
	return self;
}
