/* lattice-room-group.c - one group of the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The room list is drawn in groups, in an order the user chooses:
 *
 *   invites        invitations, always first
 *   m.favourite    Favourites (the spec's tag, so other clients agree)
 *   people         direct chats in no other group
 *   u.<name>       the user's own groups (custom tags, spec 11.25)
 *   rooms          every other room in no other group
 *   m.lowpriority  Low priority (the spec's tag)
 *
 * A room's group is a tag on the room (m.tag account data), so it
 * follows the account to every device; "people" and "rooms" are where a
 * room without such a tag goes.  The order is account data of lattice's
 * own (org.lattice.room_groups, read and written by the sync bridge).
 * This file holds the rules: which ids are groups, their names, a name
 * the user typed turned into a tag, and an order read from the network
 * made safe (lattice_room_group_normalize_order()).
 */

#include "lattice.h"

#include <string.h>

/* the built-in groups, in their default order (invites stays first) */
static const gchar *const default_order[] = {
	LATTICE_ROOM_GROUP_FAVOURITES,
	LATTICE_ROOM_GROUP_PEOPLE,
	LATTICE_ROOM_GROUP_ROOMS,
	LATTICE_ROOM_GROUP_LOW_PRIORITY,
	NULL
};

struct _LatticeRoomGroup
{
	GObject               parent_instance;

	gchar                *id;
	gchar                *name;
	LatticeRoomGroupKind  kind;
};

G_DEFINE_FINAL_TYPE(LatticeRoomGroup, lattice_room_group, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_ID,
	PROP_NAME,
	PROP_KIND,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static const GEnumValue kind_values[] = {
	{ LATTICE_ROOM_GROUP_KIND_INVITES, "LATTICE_ROOM_GROUP_KIND_INVITES", "invites" },
	{ LATTICE_ROOM_GROUP_KIND_FAVOURITES, "LATTICE_ROOM_GROUP_KIND_FAVOURITES", "favourites" },
	{ LATTICE_ROOM_GROUP_KIND_PEOPLE, "LATTICE_ROOM_GROUP_KIND_PEOPLE", "people" },
	{ LATTICE_ROOM_GROUP_KIND_ROOMS, "LATTICE_ROOM_GROUP_KIND_ROOMS", "rooms" },
	{ LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY, "LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY", "low-priority" },
	{ LATTICE_ROOM_GROUP_KIND_CUSTOM, "LATTICE_ROOM_GROUP_KIND_CUSTOM", "custom" },
	{ LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS, "LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS", "smart-folders" },
	{ 0, NULL, NULL }
};

/**
 * lattice_room_group_kind_get_type:
 *
 * Returns: the #GType of #LatticeRoomGroupKind
 */
GType
lattice_room_group_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeRoomGroupKind"), kind_values));
	return (GType)id;
}

static void
lattice_room_group_finalize(
	GObject *object
){
	LatticeRoomGroup *self = LATTICE_ROOM_GROUP(object);

	g_free(self->id);
	g_free(self->name);
	G_OBJECT_CLASS(lattice_room_group_parent_class)->finalize(object);
}

static void
lattice_room_group_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeRoomGroup *self = LATTICE_ROOM_GROUP(object);

	switch (prop_id)
	{
	case PROP_ID:
		g_value_set_string(value, self->id);
		break;
	case PROP_NAME:
		g_value_set_string(value, self->name);
		break;
	case PROP_KIND:
		g_value_set_enum(value, self->kind);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		break;
	}
}

static void
lattice_room_group_class_init(
	LatticeRoomGroupClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = lattice_room_group_finalize;
	object_class->get_property = lattice_room_group_get_property;
	/**
	 * LatticeRoomGroup:id:
	 *
	 * The group's id: a tag (`m.favourite`, `m.lowpriority`, `u.<name>`)
	 * or a built-in (`invites`, `people`, `rooms`).
	 */
	props[PROP_ID] = g_param_spec_string("id", NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRoomGroup:name:
	 *
	 * What the list's header says ("Favourites", "Work").
	 */
	props[PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeRoomGroup:kind:
	 *
	 * What the group is.
	 */
	props[PROP_KIND] = g_param_spec_enum("kind", NULL, NULL, LATTICE_TYPE_ROOM_GROUP_KIND,
	                                     LATTICE_ROOM_GROUP_KIND_ROOMS, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_room_group_init(
	LatticeRoomGroup *self
){
	(void)self;
}

/**
 * lattice_room_group_new:
 * @id: a valid group id (lattice_room_group_id_is_valid())
 *
 * Returns: (transfer full): the group, named after its id
 */
LatticeRoomGroup *
lattice_room_group_new(
	const gchar *id
){
	LatticeRoomGroup *self;

	g_return_val_if_fail(lattice_room_group_id_is_valid(id), NULL);
	self = g_object_new(LATTICE_TYPE_ROOM_GROUP, NULL);
	self->id = g_strdup(id);
	self->name = lattice_room_group_name_for_id(id);
	self->kind = lattice_room_group_kind_for_id(id);
	return self;
}

/**
 * lattice_room_group_get_id:
 * @self: a #LatticeRoomGroup
 *
 * Returns: (transfer none): the id
 */
const gchar *
lattice_room_group_get_id(
	LatticeRoomGroup *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_GROUP(self), NULL);
	return self->id;
}

/**
 * lattice_room_group_get_name:
 * @self: a #LatticeRoomGroup
 *
 * Returns: (transfer none): the name to show (plain text)
 */
const gchar *
lattice_room_group_get_name(
	LatticeRoomGroup *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_GROUP(self), NULL);
	return self->name;
}

/**
 * lattice_room_group_get_kind:
 * @self: a #LatticeRoomGroup
 *
 * Returns: what the group is
 */
LatticeRoomGroupKind
lattice_room_group_get_kind(
	LatticeRoomGroup *self
){
	g_return_val_if_fail(LATTICE_IS_ROOM_GROUP(self), LATTICE_ROOM_GROUP_KIND_ROOMS);
	return self->kind;
}

/* ── the rules ───────────────────────────────────────────────────────── */

/* Whether @text is a name the user's group may have: valid UTF-8, no
 * control characters, not blank, at most the limit. */
static gboolean
name_is_valid(
	const gchar *text
){
	const gchar *p;
	gboolean blank = TRUE;

	if (text == NULL || !g_utf8_validate(text, -1, NULL) ||
	    g_utf8_strlen(text, -1) > LATTICE_ROOM_GROUP_MAX_NAME_CHARS)
		return FALSE;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c) || c == 0x2028 || c == 0x2029)
			return FALSE;
		if (!g_unichar_isspace(c))
			blank = FALSE;
	}
	return !blank;
}

/**
 * lattice_room_group_id_is_valid:
 * @id: (nullable): a candidate id
 *
 * Returns: whether @id names a group: a built-in, or `u.` followed by a
 *   valid name (what lattice_room_group_id_for_name() makes)
 */
gboolean
lattice_room_group_id_is_valid(
	const gchar *id
){
	if (id == NULL)
		return FALSE;
	if (strcmp(id, LATTICE_ROOM_GROUP_INVITES) == 0 || strcmp(id, LATTICE_ROOM_GROUP_FAVOURITES) == 0 ||
	    strcmp(id, LATTICE_ROOM_GROUP_PEOPLE) == 0 || strcmp(id, LATTICE_ROOM_GROUP_ROOMS) == 0 ||
	    strcmp(id, LATTICE_ROOM_GROUP_LOW_PRIORITY) == 0 || strcmp(id, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
		return TRUE;
	return g_str_has_prefix(id, "u.") && strlen(id) <= 255 && name_is_valid(id + 2) &&
	       !g_unichar_isspace(g_utf8_get_char(id + 2));
}

/**
 * lattice_room_group_kind_for_id:
 * @id: a group id
 *
 * Returns: what the group is (%LATTICE_ROOM_GROUP_KIND_CUSTOM for `u.*`)
 */
LatticeRoomGroupKind
lattice_room_group_kind_for_id(
	const gchar *id
){
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_INVITES) == 0)
		return LATTICE_ROOM_GROUP_KIND_INVITES;
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_FAVOURITES) == 0)
		return LATTICE_ROOM_GROUP_KIND_FAVOURITES;
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_PEOPLE) == 0)
		return LATTICE_ROOM_GROUP_KIND_PEOPLE;
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_LOW_PRIORITY) == 0)
		return LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY;
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
		return LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS;
	if (id != NULL && g_str_has_prefix(id, "u."))
		return LATTICE_ROOM_GROUP_KIND_CUSTOM;
	return LATTICE_ROOM_GROUP_KIND_ROOMS;
}

/**
 * lattice_room_group_name_for_id:
 * @id: a group id
 *
 * Returns: (transfer full): the name to show: "Invites", "Favourites",
 *   "People", "Rooms", "Low priority", or a custom tag without its `u.`
 */
gchar *
lattice_room_group_name_for_id(
	const gchar *id
){
	switch (lattice_room_group_kind_for_id(id))
	{
	case LATTICE_ROOM_GROUP_KIND_INVITES:
		return g_strdup("Invites");
	case LATTICE_ROOM_GROUP_KIND_FAVOURITES:
		return g_strdup("Favourites");
	case LATTICE_ROOM_GROUP_KIND_PEOPLE:
		return g_strdup("People");
	case LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY:
		return g_strdup("Low priority");
	case LATTICE_ROOM_GROUP_KIND_CUSTOM:
		return g_strdup(id + 2);
	case LATTICE_ROOM_GROUP_KIND_SMART_FOLDERS:
		return g_strdup("Smart folders");
	case LATTICE_ROOM_GROUP_KIND_ROOMS:
	default:
		return g_strdup("Rooms");
	}
}

/**
 * lattice_room_group_id_for_name:
 * @name: what the user typed
 * @error: return location for a #GError
 *
 * The id of a group of the user's: `u.` and the name, trimmed.  Typing a
 * built-in's name ("Favourites", "people") gives the built-in.
 * %LATTICE_ERROR_INVALID for a blank name, control characters or more
 * than %LATTICE_ROOM_GROUP_MAX_NAME_CHARS characters.
 *
 * Returns: (transfer full) (nullable): the group id
 */
gchar *
lattice_room_group_id_for_name(
	const gchar  *name,
	GError      **error
){
	g_autofree gchar *trimmed = NULL;
	g_autofree gchar *folded = NULL;
	guint i;

	trimmed = (name != NULL) ? g_strstrip(g_strdup(name)) : NULL;
	if (!name_is_valid(trimmed))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		            "A group needs a name of 1 to %d characters, without control characters",
		            LATTICE_ROOM_GROUP_MAX_NAME_CHARS);
		return NULL;
	}
	/* a built-in by its name or id */
	folded = g_utf8_casefold(trimmed, -1);
	for (i = 0; default_order[i] != NULL; i++)
	{
		g_autofree gchar *builtin = lattice_room_group_name_for_id(default_order[i]);
		g_autofree gchar *builtin_folded = g_utf8_casefold(builtin, -1);

		if (strcmp(folded, builtin_folded) == 0 || strcmp(trimmed, default_order[i]) == 0)
			return g_strdup(default_order[i]);
	}
	if (g_str_has_prefix(trimmed, "u.") && lattice_room_group_id_is_valid(trimmed))
		return g_steal_pointer(&trimmed);
	return g_strconcat("u.", trimmed, NULL);
}

/**
 * lattice_room_group_normalize_order:
 * @ids: (array zero-terminated=1) (nullable): an order, e.g. read from
 *   the account (untrusted)
 *
 * Makes an order safe and whole: ids that are no group, duplicates,
 * `invites` and `smart_folders` (always first, never ordered) are dropped, at most
 * %LATTICE_ROOM_GROUP_MAX_GROUPS are kept, and a built-in that is
 * missing goes back where the default order has it (after the built-in
 * before it, else first).
 *
 * Returns: (transfer full) (array zero-terminated=1): the order
 */
gchar **
lattice_room_group_normalize_order(
	const gchar * const *ids
){
	GPtrArray *out;
	guint i;
	guint j;

	out = g_ptr_array_new();
	for (i = 0; ids != NULL && ids[i] != NULL && out->len < LATTICE_ROOM_GROUP_MAX_GROUPS - 4; i++)
	{
		gboolean seen = FALSE;

		if (!lattice_room_group_id_is_valid(ids[i]) || strcmp(ids[i], LATTICE_ROOM_GROUP_INVITES) == 0 ||
		    strcmp(ids[i], LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
			continue;
		for (j = 0; j < out->len && !seen; j++)
			seen = strcmp(g_ptr_array_index(out, j), ids[i]) == 0;
		if (!seen)
			g_ptr_array_add(out, g_strdup(ids[i]));
	}
	/* the built-ins every order has */
	for (i = 0; default_order[i] != NULL; i++)
	{
		gboolean present = FALSE;
		guint at = 0;

		for (j = 0; j < out->len && !present; j++)
			present = strcmp(g_ptr_array_index(out, j), default_order[i]) == 0;
		if (present)
			continue;
		/* after the built-in before it in the default order */
		if (i > 0)
			for (j = 0; j < out->len; j++)
				if (strcmp(g_ptr_array_index(out, j), default_order[i - 1]) == 0)
					at = j + 1;
		g_ptr_array_insert(out, (gint)at, g_strdup(default_order[i]));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}
