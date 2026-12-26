/* lattice-space.c - spaces: the hierarchy, joining from it, managing children
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A space is a room (type m.space) whose m.space.child state events name
 * its rooms.  The room list already knows which joined rooms belong to
 * which space (the bridge reads children and parents; the room list
 * model follows sub-spaces), so this file covers the rest:
 *
 *   - browsing a space's hierarchy (GET /hierarchy through matrix-glib's
 *     matrix_client_get_space_hierarchy_async()), including rooms the
 *     user has not joined, as LatticeSpaceChild objects;
 *   - joining one of them with the `via` servers the space lists
 *     (a room id alone is not routable over federation);
 *   - adding a room to a space and removing it (m.space.child state on
 *     the space, after a power check).
 *
 * The hierarchy is a stranger's JSON: every string is checked (room ids
 * and aliases validated by matrix-glib's id helpers, avatars mxc:// only,
 * names and topics cleaned to one line of bounded length), `via` lists
 * are server names only and cut at LATTICE_SPACE_MAX_VIA, and a page is
 * read for at most LATTICE_SPACE_HIERARCHY_MAX_ROOMS rooms.
 *
 *   - creating a space (matrix-glib v0.6.2's MatrixCreateRoomOptions with
 *     the m.space room type), optionally with rooms the account already
 *     holds as its first children.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* ── LatticeSpaceChild ───────────────────────────────────────────────── */

/**
 * LatticeSpaceChild:
 *
 * One room of a space's hierarchy, joined or not.
 */
struct _LatticeSpaceChild
{
	GObject          parent_instance;

	gchar           *room_id;
	gchar           *parent_id;
	gchar           *name;
	gchar           *topic;
	gchar           *alias;
	gchar           *avatar_mxc;
	guint            members;
	LatticeJoinRule  join_rule;
	gboolean         is_space;
	gboolean         suggested;
	gboolean         world_readable;
	gboolean         joined;
	gchar          **via;
};

G_DEFINE_FINAL_TYPE(LatticeSpaceChild, lattice_space_child, G_TYPE_OBJECT)

static void
lattice_space_child_finalize(
	GObject *object
){
	LatticeSpaceChild *self;

	self = LATTICE_SPACE_CHILD(object);
	g_free(self->room_id);
	g_free(self->parent_id);
	g_free(self->name);
	g_free(self->topic);
	g_free(self->alias);
	g_free(self->avatar_mxc);
	g_strfreev(self->via);
	G_OBJECT_CLASS(lattice_space_child_parent_class)->finalize(object);
}

static void
lattice_space_child_class_init(
	LatticeSpaceChildClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_space_child_finalize;
}

static void
lattice_space_child_init(
	LatticeSpaceChild *self
){
	(void)self;
}

/**
 * lattice_space_child_get_room_id:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none): the room id
 */
const gchar *
lattice_space_child_get_room_id(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->room_id;
}

/**
 * lattice_space_child_get_parent_id:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (nullable): the space (or sub-space) that
 *   lists this room
 */
const gchar *
lattice_space_child_get_parent_id(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->parent_id;
}

/**
 * lattice_space_child_get_name:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (nullable): the room name (one clean line)
 */
const gchar *
lattice_space_child_get_name(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->name;
}

/**
 * lattice_space_child_get_topic:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (nullable): the topic (one clean line)
 */
const gchar *
lattice_space_child_get_topic(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->topic;
}

/**
 * lattice_space_child_get_canonical_alias:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (nullable): the canonical alias
 */
const gchar *
lattice_space_child_get_canonical_alias(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->alias;
}

/**
 * lattice_space_child_get_avatar_mxc:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (nullable): the avatar (`mxc://` only)
 */
const gchar *
lattice_space_child_get_avatar_mxc(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_space_child_get_member_count:
 * @self: a #LatticeSpaceChild
 *
 * Returns: the joined members the server reports
 */
guint
lattice_space_child_get_member_count(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), 0);
	return self->members;
}

/**
 * lattice_space_child_get_join_rule:
 * @self: a #LatticeSpaceChild
 *
 * Returns: who may join
 */
LatticeJoinRule
lattice_space_child_get_join_rule(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), LATTICE_JOIN_RULE_UNKNOWN);
	return self->join_rule;
}

/**
 * lattice_space_child_get_is_space:
 * @self: a #LatticeSpaceChild
 *
 * Returns: whether the child is a space itself (a sub-space)
 */
gboolean
lattice_space_child_get_is_space(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), FALSE);
	return self->is_space;
}

/**
 * lattice_space_child_get_suggested:
 * @self: a #LatticeSpaceChild
 *
 * Returns: whether the space suggests this room to its members
 */
gboolean
lattice_space_child_get_suggested(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), FALSE);
	return self->suggested;
}

/**
 * lattice_space_child_get_world_readable:
 * @self: a #LatticeSpaceChild
 *
 * Returns: whether anyone may read the history without joining
 */
gboolean
lattice_space_child_get_world_readable(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), FALSE);
	return self->world_readable;
}

/**
 * lattice_space_child_get_joined:
 * @self: a #LatticeSpaceChild
 *
 * Returns: whether the account has already joined the room
 */
gboolean
lattice_space_child_get_joined(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), FALSE);
	return self->joined;
}

/**
 * lattice_space_child_get_via:
 * @self: a #LatticeSpaceChild
 *
 * Returns: (transfer none) (array zero-terminated=1): the servers to
 *   join through (may be empty)
 */
const gchar * const *
lattice_space_child_get_via(
	LatticeSpaceChild *self
){
	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	return (const gchar * const *)self->via;
}

/**
 * lattice_space_child_describe:
 * @self: a #LatticeSpaceChild
 *
 * One line for a list row's subtitle: "Space · 12 members · suggested ·
 * joined" (plain text, never markup).
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_space_child_describe(
	LatticeSpaceChild *self
){
	GString *out;

	g_return_val_if_fail(LATTICE_IS_SPACE_CHILD(self), NULL);
	out = g_string_new(self->is_space ? "Space" : "Room");
	g_string_append_printf(out, " \xc2\xb7 %u member%s", self->members, self->members == 1 ? "" : "s");
	if (self->join_rule == LATTICE_JOIN_RULE_KNOCK || self->join_rule == LATTICE_JOIN_RULE_KNOCK_RESTRICTED)
		g_string_append(out, " \xc2\xb7 ask to join");
	else if (self->join_rule == LATTICE_JOIN_RULE_INVITE)
		g_string_append(out, " \xc2\xb7 invite only");
	if (self->suggested)
		g_string_append(out, " \xc2\xb7 suggested");
	if (self->joined)
		g_string_append(out, " \xc2\xb7 joined");
	return g_string_free(out, FALSE);
}

/* ── parsing a hierarchy page ────────────────────────────────────────── */

static const gchar *
member_string(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, member))
		return NULL;
	node = json_object_get_member(object, member);
	if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	return json_node_get_string(node);
}

static gboolean
member_bool(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, member))
		return FALSE;
	node = json_object_get_member(object, member);
	return JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_BOOLEAN &&
	       json_node_get_boolean(node);
}

static JsonObject *
member_object(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, member))
		return NULL;
	node = json_object_get_member(object, member);
	return JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
member_array(
	JsonObject  *object,
	const gchar *member
){
	JsonNode *node;

	if (object == NULL || !json_object_has_member(object, member))
		return NULL;
	node = json_object_get_member(object, member);
	return JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* The join rule's name in m.room.join_rules terms. */
static LatticeJoinRule
join_rule_from_string(
	const gchar *rule
){
	if (g_strcmp0(rule, "public") == 0)
		return LATTICE_JOIN_RULE_PUBLIC;
	if (g_strcmp0(rule, "invite") == 0)
		return LATTICE_JOIN_RULE_INVITE;
	if (g_strcmp0(rule, "knock") == 0)
		return LATTICE_JOIN_RULE_KNOCK;
	if (g_strcmp0(rule, "restricted") == 0)
		return LATTICE_JOIN_RULE_RESTRICTED;
	if (g_strcmp0(rule, "knock_restricted") == 0)
		return LATTICE_JOIN_RULE_KNOCK_RESTRICTED;
	if (g_strcmp0(rule, "private") == 0)
		return LATTICE_JOIN_RULE_PRIVATE;
	return LATTICE_JOIN_RULE_UNKNOWN;
}

/* A `via` list: server names only, at most LATTICE_SPACE_MAX_VIA. */
static gchar **
parse_via(
	JsonArray *array
){
	g_autoptr(GPtrArray) out = NULL;
	guint i;
	guint n;

	out = g_ptr_array_new_with_free_func(g_free);
	n = (array != NULL) ? json_array_get_length(array) : 0;
	for (i = 0; i < n && out->len < LATTICE_SPACE_MAX_VIA; i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		const gchar *server;

		if (!JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
			continue;
		server = json_node_get_string(node);
		if (matrix_id_is_valid_server_name(server))
			g_ptr_array_add(out, g_strdup(server));
	}
	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&out), FALSE);
}

/* What a parent's m.space.child event says about a child. */
typedef struct
{
	gchar    *parent;
	gchar   **via;
	gboolean  suggested;
} ChildLink;

static void
child_link_free(
	gpointer data
){
	ChildLink *link;

	link = data;
	g_free(link->parent);
	g_strfreev(link->via);
	g_free(link);
}

/*
 * collect_links:
 *
 * Reads every room's children_state: child id -> (parent, via, suggested).
 * A child event without a valid `via` is a removed child (spec) and is
 * not a link.  The first parent seen wins.
 */
static void
collect_links(
	JsonArray  *rooms,
	guint       n,
	GHashTable *links
){
	guint i;

	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(rooms, i);
		JsonObject *room;
		JsonArray *state;
		const gchar *parent;
		guint j;
		guint m;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		room = json_node_get_object(node);
		parent = member_string(room, "room_id");
		if (parent == NULL || !matrix_id_is_valid_room_id(parent))
			continue;
		state = member_array(room, "children_state");
		m = (state != NULL) ? MIN(json_array_get_length(state), LATTICE_SPACE_HIERARCHY_MAX_ROOMS) : 0;
		for (j = 0; j < m; j++)
		{
			JsonNode *ev = json_array_get_element(state, j);
			JsonObject *event;
			JsonObject *content;
			const gchar *child;
			ChildLink *link;
			gchar **via;

			if (!JSON_NODE_HOLDS_OBJECT(ev))
				continue;
			event = json_node_get_object(ev);
			if (g_strcmp0(member_string(event, "type"), "m.space.child") != 0)
				continue;
			child = member_string(event, "state_key");
			if (child == NULL || !matrix_id_is_valid_room_id(child) || g_hash_table_contains(links, child))
				continue;
			content = member_object(event, "content");
			via = parse_via(member_array(content, "via"));
			if (via[0] == NULL)
			{
				g_strfreev(via);
				continue;
			}
			link = g_new0(ChildLink, 1);
			link->parent = g_strdup(parent);
			link->via = via;
			link->suggested = member_bool(content, "suggested");
			g_hash_table_insert(links, g_strdup(child), link);
		}
	}
}

/* One room entry of the page, or NULL when it is malformed. */
static LatticeSpaceChild *
child_from_json(
	JsonObject *room,
	GHashTable *links
){
	LatticeSpaceChild *self;
	const gchar *room_id;
	const gchar *value;
	JsonNode *node;
	ChildLink *link;

	room_id = member_string(room, "room_id");
	if (room_id == NULL || !matrix_id_is_valid_room_id(room_id))
		return NULL;
	self = g_object_new(LATTICE_TYPE_SPACE_CHILD, NULL);
	self->room_id = g_strdup(room_id);
	value = member_string(room, "name");
	self->name = (value != NULL && *value != '\0') ? lattice_convert_clean_line(value, 128) : NULL;
	value = member_string(room, "topic");
	self->topic = (value != NULL && *value != '\0') ? lattice_convert_clean_line(value, 300) : NULL;
	value = member_string(room, "canonical_alias");
	self->alias = (value != NULL && matrix_id_is_valid_room_alias(value)) ? g_strdup(value) : NULL;
	value = member_string(room, "avatar_url");
	self->avatar_mxc = (value != NULL && matrix_mxc_uri_is_valid(value)) ? g_strdup(value) : NULL;
	node = json_object_has_member(room, "num_joined_members")
	       ? json_object_get_member(room, "num_joined_members") : NULL;
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_INT64)
		self->members = (guint)CLAMP(json_node_get_int(node), 0, G_MAXUINT);
	self->join_rule = join_rule_from_string(member_string(room, "join_rule"));
	self->is_space = g_strcmp0(member_string(room, "room_type"), "m.space") == 0;
	self->world_readable = member_bool(room, "world_readable");
	link = g_hash_table_lookup(links, room_id);
	if (link != NULL)
	{
		self->parent_id = g_strdup(link->parent);
		self->via = g_strdupv(link->via);
		self->suggested = link->suggested;
	}
	else
	{
		/* not linked by anything on this page: route through its own server */
		g_autofree gchar *server = matrix_id_get_server_name(room_id);
		const gchar *one[] = { server, NULL };

		self->via = (server != NULL && matrix_id_is_valid_server_name(server)) ? g_strdupv((gchar **)one)
		                                                                       : g_new0(gchar *, 1);
	}
	return self;
}

/*
 * children_from_node:
 *
 * A hierarchy page (the /hierarchy body) as LatticeSpaceChild objects:
 * every room except @space_id itself, in the server's order, duplicates
 * dropped; @next_batch gets the paging token when it is a sane string.
 */
static GListStore *
children_from_node(
	JsonNode     *root_node,
	const gchar  *space_id,
	gchar       **next_batch,
	GError      **error
){
	g_autoptr(GHashTable) links = NULL;
	g_autoptr(GHashTable) seen = NULL;
	GListStore *store;
	JsonObject *root;
	JsonArray *rooms;
	const gchar *next;
	guint i;
	guint n;

	if (next_batch != NULL)
		*next_batch = NULL;
	root = (root_node != NULL && JSON_NODE_HOLDS_OBJECT(root_node)) ? json_node_get_object(root_node) : NULL;
	rooms = member_array(root, "rooms");
	if (rooms == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the space hierarchy has no room list");
		return NULL;
	}
	n = MIN(json_array_get_length(rooms), LATTICE_SPACE_HIERARCHY_MAX_ROOMS);
	links = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, child_link_free);
	seen = g_hash_table_new(g_str_hash, g_str_equal);
	collect_links(rooms, n, links);
	store = g_list_store_new(LATTICE_TYPE_SPACE_CHILD);
	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(rooms, i);
		g_autoptr(LatticeSpaceChild) child = NULL;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		child = child_from_json(json_node_get_object(node), links);
		if (child == NULL || g_strcmp0(child->room_id, space_id) == 0 ||
		    g_hash_table_contains(seen, child->room_id))
			continue;
		g_hash_table_add(seen, child->room_id);
		g_list_store_append(store, child);
	}
	next = member_string(root, "next_batch");
	if (next_batch != NULL && next != NULL && *next != '\0' && strlen(next) < 1024 &&
	    g_utf8_validate(next, -1, NULL))
	{
		const gchar *p;
		gboolean clean = TRUE;

		for (p = next; *p != '\0'; p++)
			if (g_ascii_iscntrl(*p))
				clean = FALSE;
		if (clean)
			*next_batch = g_strdup(next);
	}
	return store;
}

/**
 * lattice_space_hierarchy_parse:
 * @json: a `/hierarchy` response body (untrusted)
 * @space_id: (nullable): the space asked for (left out of the result)
 * @next_batch: (out) (optional) (nullable) (transfer full): the token of
 *   the next page
 * @error: return location for a #GError
 *
 * Parses one page of a space hierarchy, as
 * lattice_account_get_space_hierarchy_async() does: each child gets the
 * `via` servers and the suggested flag from its parent's m.space.child
 * event on the page.
 *
 * Returns: (transfer full) (nullable): a #GListModel of
 *   #LatticeSpaceChild, or %NULL with @error (%LATTICE_ERROR_INVALID)
 */
GListModel *
lattice_space_hierarchy_parse(
	const gchar  *json,
	const gchar  *space_id,
	gchar       **next_batch,
	GError      **error
){
	g_autoptr(JsonParser) parser = NULL;

	if (next_batch != NULL)
		*next_batch = NULL;
	if (json == NULL || strlen(json) > 8 * 1024 * 1024)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no space hierarchy, or too large");
		return NULL;
	}
	parser = json_parser_new_immutable();
	if (!json_parser_load_from_data(parser, json, -1, NULL))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the space hierarchy is not JSON");
		return NULL;
	}
	return (GListModel *)children_from_node(json_parser_get_root(parser), space_id, next_batch, error);
}

/* ── the account's hierarchy ─────────────────────────────────────────── */

typedef struct
{
	gchar      *space_id;
	gchar      *next_batch;
} HierarchyData;

static void
hierarchy_data_free(
	gpointer data
){
	HierarchyData *hd;

	hd = data;
	g_free(hd->space_id);
	g_free(hd->next_batch);
	g_free(hd);
}

/* Marks the children the room list already has as joined. */
static void
mark_joined(
	GListModel           *children,
	LatticeRoomListModel *rooms
){
	guint i;

	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(children); i++)
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(children, i);
		LatticeRoomListItem *item = lattice_room_list_model_lookup(rooms, child->room_id);

		child->joined = item != NULL &&
		                !(lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE);
	}
}

static gpointer
read_hierarchy(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	JsonArray *list = lattice_ipc_get_array(reply, "children");
	GListStore *store = g_list_store_new(LATTICE_TYPE_SPACE_CHILD);
	HierarchyData *hd = g_new0(HierarchyData, 1);
	guint i;

	(void)error;
	hd->next_batch = g_strdup(lattice_ipc_get_string(reply, "next"));
	g_task_set_task_data(task, hd, hierarchy_data_free);
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autoptr(LatticeSpaceChild) child = NULL;

		if (o == NULL || lattice_ipc_get_string(o, "room_id") == NULL)
			continue;
		child = g_object_new(LATTICE_TYPE_SPACE_CHILD, NULL);
		child->room_id = g_strdup(lattice_ipc_get_string(o, "room_id"));
		child->parent_id = g_strdup(lattice_ipc_get_string(o, "parent_id"));
		child->name = g_strdup(lattice_ipc_get_string(o, "name"));
		child->topic = g_strdup(lattice_ipc_get_string(o, "topic"));
		child->alias = g_strdup(lattice_ipc_get_string(o, "canonical_alias"));
		child->avatar_mxc = g_strdup(lattice_ipc_get_string(o, "avatar_mxc"));
		child->members = (guint)CLAMP(lattice_ipc_get_int(o, "members", 0), 0, G_MAXINT);
		child->join_rule = (LatticeJoinRule)lattice_ipc_get_enum(o, "join_rule", LATTICE_TYPE_JOIN_RULE,
		                                                         LATTICE_JOIN_RULE_UNKNOWN);
		child->is_space = lattice_ipc_get_bool(o, "space");
		child->suggested = lattice_ipc_get_bool(o, "suggested");
		child->world_readable = lattice_ipc_get_bool(o, "world_readable");
		child->joined = lattice_ipc_get_bool(o, "joined");
		child->via = lattice_ipc_get_strv(o, "via");
		if (child->via == NULL)
			child->via = g_new0(gchar *, 1);
		g_list_store_append(store, child);
	}
	return store;
}

static void
on_hierarchy(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autoptr(JsonNode) node = NULL;
	GListStore *store;
	HierarchyData *hd;
	GError *error;

	task = G_TASK(user_data);
	hd = g_task_get_task_data(task);
	error = NULL;
	node = matrix_client_get_space_hierarchy_finish(MATRIX_CLIENT(source), result, &error);
	if (node == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	store = children_from_node(node, hd->space_id, &hd->next_batch, &error);
	if (store == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	mark_joined(G_LIST_MODEL(store), lattice_account_get_rooms(LATTICE_ACCOUNT(g_task_get_source_object(task))));
	g_task_return_pointer(task, store, g_object_unref);
}

/**
 * lattice_account_get_space_hierarchy_async:
 * @self: a #LatticeAccount
 * @space_id: the space's room id
 * @from: (nullable): the next-batch token of the previous page
 * @limit: rooms per page (0 for the server's default)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_get_space_hierarchy_finish()
 * @user_data: data for @callback
 *
 * Browses a space: its rooms and sub-spaces, joined or not.
 */
void
lattice_account_get_space_hierarchy_async(
	LatticeAccount      *self,
	const gchar         *space_id,
	const gchar         *from,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	HierarchyData *hd;
	MatrixClient *client;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_get_space_hierarchy_async, read_hierarchy, g_object_unref, cancellable, callback, user_data,
	                                "space.children",
	                                "room", 's', space_id,
	                                "from", 's', from,
	                                "limit", 'i', (gint64)limit, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_get_space_hierarchy_async);
	hd = g_new0(HierarchyData, 1);
	hd->space_id = g_strdup(space_id);
	g_task_set_task_data(task, hd, hierarchy_data_free);
	client = lattice_account_get_client_internal(self);
	if (client == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return;
	}
	if (space_id == NULL || !matrix_id_is_valid_room_id(space_id))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room id");
		g_object_unref(task);
		return;
	}
	matrix_client_get_space_hierarchy_async(client, space_id, from, MIN(limit, 100), cancellable, on_hierarchy,
	                                        task);
}

/**
 * lattice_account_get_space_hierarchy_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @next_batch: (out) (optional) (nullable) (transfer full): the token of
 *   the next page, %NULL on the last one
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of
 *   #LatticeSpaceChild
 */
GListModel *
lattice_account_get_space_hierarchy_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **next_batch,
	GError         **error
){
	HierarchyData *hd;

	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	hd = g_task_get_task_data(G_TASK(result));
	if (next_batch != NULL)
		*next_batch = g_task_had_error(G_TASK(result)) || hd == NULL ? NULL : g_strdup(hd->next_batch);
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
on_joined_via(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *room_id;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	room_id = matrix_client_join_room_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/* Whether every entry of @via is a server name (and there are not too many). */
static gboolean
via_valid(
	const gchar * const *via
){
	guint i;

	for (i = 0; via != NULL && via[i] != NULL; i++)
		if (i >= LATTICE_SPACE_MAX_VIA || !matrix_id_is_valid_server_name(via[i]))
			return FALSE;
	return TRUE;
}

/**
 * lattice_account_join_room_via_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @room_id_or_alias: the room
 * @via: (nullable) (array zero-terminated=1): servers to join through
 *   (from lattice_space_child_get_via())
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Joins a room found in a space hierarchy or a preview: a room id alone
 * cannot be joined over federation without servers that know it.
 */
void
lattice_account_join_room_via_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	const gchar * const *via,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_join_room_via_async, lattice_remote_read_room, g_free, cancellable, callback, user_data,
	                                "room.join",
	                                "room", 's', room_id_or_alias,
	                                "via", 'v', via, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_join_room_via_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return;
	}
	if (!via_valid(via))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid server list");
		g_object_unref(task);
		return;
	}
	matrix_client_join_room_async(client, room_id_or_alias, via, cancellable, on_joined_via, task);
}

/* ── creating a space ────────────────────────────────────────────────── */

static void
on_space_created(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	gchar *room_id;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	room_id = matrix_client_create_room_with_options_finish(MATRIX_CLIENT(source), result, &error);
	if (room_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, room_id, g_free);
}

/*
 * space_child_via:
 *
 * The server a space names for one of its children: the room id's
 * own server, or (for room ids without one, room version 12) the
 * account's.  NULL when neither is a valid server name.
 */
static gchar *
space_child_via(
	LatticeAccount *self,
	const gchar    *room_id
){
	g_autofree gchar *server = matrix_id_get_server_name(room_id);

	if (server != NULL && matrix_id_is_valid_server_name(server))
		return g_steal_pointer(&server);
	g_clear_pointer(&server, g_free);
	server = matrix_id_get_server_name(lattice_account_get_user_id(self));
	if (server != NULL && matrix_id_is_valid_server_name(server))
		return g_steal_pointer(&server);
	return NULL;
}

/**
 * lattice_account_create_space_async: (finish-func room_finish)
 * @self: a #LatticeAccount
 * @name: the space's name
 * @topic: (nullable): the topic
 * @public_space: anyone may join (and find it once published) instead
 *   of invite only
 * @children: (nullable) (array zero-terminated=1): rooms the account
 *   already holds, added as the space's first children
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_room_finish()
 * @user_data: data for @callback
 *
 * Creates a space (a room of type m.space, through matrix-glib's
 * MatrixCreateRoomOptions).  Every child must be a valid room id of a
 * room this account holds (a space can only gather what the user can
 * see), at most %MATRIX_CREATE_ROOM_MAX_CHILDREN of them; each names its
 * own server (or the account's) as `via`.  Anything else is refused with
 * %LATTICE_ERROR_INVALID before a request is made.  The new room id is
 * returned by lattice_account_room_finish().
 */
void
lattice_account_create_space_async(
	LatticeAccount      *self,
	const gchar         *name,
	const gchar         *topic,
	gboolean             public_space,
	const gchar * const *children,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;
	g_autoptr(MatrixCreateRoomOptions) options = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *clean_name = NULL;
	guint i;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_create_space_async, lattice_remote_read_room, g_free, cancellable, callback, user_data,
	                                "space.create",
	                                "name", 's', name,
	                                "topic", 's', topic,
	                                "public", 'b', public_space,
	                                "children", 'v', children, NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_create_space_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return;
	}
	clean_name = (name != NULL) ? g_strstrip(g_strdup(name)) : NULL;
	if (clean_name == NULL || *clean_name == '\0' || !g_utf8_validate(clean_name, -1, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "a space needs a name");
		g_object_unref(task);
		return;
	}
	options = matrix_create_room_options_new_space();
	matrix_create_room_options_set_name(options, clean_name);
	if (topic != NULL && *topic != '\0')
		matrix_create_room_options_set_topic(options, topic);
	matrix_create_room_options_set_preset(options, public_space ? MATRIX_ROOM_PRESET_PUBLIC_CHAT
	                                                            : MATRIX_ROOM_PRESET_PRIVATE_CHAT);

	/* children: rooms this account holds, each with one via server */
	for (i = 0; children != NULL && children[i] != NULL; i++)
	{
		g_autofree gchar *server = NULL;
		const gchar *via[2] = { NULL, NULL };

		if (i >= MATRIX_CREATE_ROOM_MAX_CHILDREN || !matrix_id_is_valid_room_id(children[i]) ||
		    lattice_account_get_room(self, children[i]) == NULL ||
		    (server = space_child_via(self, children[i])) == NULL)
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                        i >= MATRIX_CREATE_ROOM_MAX_CHILDREN ? "too many rooms for a new space"
			                                                              : "a space can only hold your own rooms");
			g_object_unref(task);
			return;
		}
		via[0] = server;
		if (!matrix_create_room_options_add_space_child(options, children[i], via, FALSE, &error))
		{
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "%s", error->message);
			g_object_unref(task);
			return;
		}
	}
	matrix_client_create_room_with_options_async(client, options, cancellable, on_space_created, task);
}

/* ── the app: the active account, or the offline demo ────────────────── */

/*
 * demo_hierarchy:
 *
 * The demo has no server: its hierarchy is the rooms it files directly
 * under the space (all joined, invitations excepted) plus, for the
 * project space, one suggested room to show joining.
 */
static GListStore *
demo_hierarchy(
	LatticeApp  *app,
	const gchar *space_id
){
	g_autoptr(GListModel) items = NULL;
	GListStore *store;
	guint i;

	items = lattice_room_list_model_list_in_space(lattice_app_get_rooms(app), space_id, TRUE);
	store = g_list_store_new(LATTICE_TYPE_SPACE_CHILD);
	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(items, i);
		g_autoptr(LatticeSpaceChild) child = g_object_new(LATTICE_TYPE_SPACE_CHILD, NULL);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(item);
		const gchar *via[] = { "lattice.demo", NULL };

		child->room_id = g_strdup(lattice_room_list_item_get_room_id(item));
		child->parent_id = g_strdup(space_id);
		child->name = g_strdup(lattice_room_list_item_get_name(item));
		child->topic = g_strdup(lattice_room_list_item_get_topic(item));
		child->alias = g_strdup(lattice_room_list_item_get_canonical_alias(item));
		child->is_space = (flags & LATTICE_ROOM_FLAGS_SPACE) != 0;
		child->joined = !(flags & LATTICE_ROOM_FLAGS_INVITE);
		child->join_rule = LATTICE_JOIN_RULE_INVITE;
		child->members = 4;
		child->via = g_strdupv((gchar **)via);
		g_list_store_append(store, child);
	}
	if (g_strcmp0(space_id, LATTICE_DEMO_SPACE_PROJECT) == 0)
	{
		g_autoptr(LatticeSpaceChild) extra = g_object_new(LATTICE_TYPE_SPACE_CHILD, NULL);
		const gchar *via[] = { "lattice.demo", NULL };

		extra->room_id = g_strdup("!offtopic:lattice.demo");
		extra->parent_id = g_strdup(space_id);
		extra->name = g_strdup("Lattice Off-topic");
		extra->topic = g_strdup("Everything else");
		extra->alias = g_strdup("#lattice-offtopic:lattice.demo");
		extra->join_rule = LATTICE_JOIN_RULE_PUBLIC;
		extra->members = 37;
		extra->suggested = TRUE;
		extra->world_readable = TRUE;
		extra->via = g_strdupv((gchar **)via);
		g_list_store_append(store, extra);
	}
	return store;
}

static void
on_app_hierarchy(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *next = NULL;
	GListModel *children;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	children = lattice_account_get_space_hierarchy_finish(LATTICE_ACCOUNT(source), result, &next, &error);
	if (children == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	g_object_set_data_full(G_OBJECT(task), "lattice-next", g_steal_pointer(&next), g_free);
	g_task_return_pointer(task, children, g_object_unref);
}

/**
 * lattice_app_get_space_hierarchy_async:
 * @self: a #LatticeApp
 * @space_id: the space's room id
 * @from: (nullable): the next-batch token of the previous page
 * @limit: rooms per page (0 for the server's default)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_app_get_space_hierarchy_finish()
 * @user_data: data for @callback
 *
 * lattice_account_get_space_hierarchy_async() on the active account; the
 * offline demo answers with the rooms it files under the space.
 */
void
lattice_app_get_space_hierarchy_async(
	LatticeApp          *self,
	const gchar         *space_id,
	const gchar         *from,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	LatticeAccount *account;

	g_return_if_fail(LATTICE_IS_APP(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_app_get_space_hierarchy_async);
	if (lattice_app_get_demo(self))
	{
		g_task_return_pointer(task, demo_hierarchy(self, space_id), g_object_unref);
		g_object_unref(task);
		return;
	}
	account = lattice_app_get_active_account(self);
	if (account == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not signed in");
		g_object_unref(task);
		return;
	}
	lattice_account_get_space_hierarchy_async(account, space_id, from, limit, cancellable, on_app_hierarchy, task);
}

/**
 * lattice_app_get_space_hierarchy_finish:
 * @self: a #LatticeApp
 * @result: the #GAsyncResult
 * @next_batch: (out) (optional) (nullable) (transfer full): the next
 *   page's token
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of
 *   #LatticeSpaceChild
 */
GListModel *
lattice_app_get_space_hierarchy_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	gchar        **next_batch,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	if (next_batch != NULL)
		*next_batch = g_strdup(g_object_get_data(G_OBJECT(result), "lattice-next"));
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── a space's children ──────────────────────────────────────────────── */

/**
 * lattice_room_get_space_children:
 * @self: a #LatticeRoom (a space)
 *
 * Returns: (transfer full) (array zero-terminated=1): the room ids the
 *   space lists (empty for a room that is not a space)
 */
gchar **
lattice_room_get_space_children(
	LatticeRoom *self
){
	MatrixRoom *room;
	gchar **children;

	g_return_val_if_fail(LATTICE_IS_ROOM(self), NULL);
	if (lattice_room_get_details_internal(self) != NULL)
	{
		children = lattice_ipc_get_strv(lattice_room_get_details_internal(self), "children");
		return children != NULL ? children : g_new0(gchar *, 1);
	}
	room = lattice_room_get_matrix_room_internal(self);
	children = (room != NULL) ? matrix_room_get_space_children(room) : NULL;
	return (children != NULL) ? children : g_new0(gchar *, 1);
}

static void
on_child_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = NULL;
	g_autofree gchar *event_id = NULL;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	event_id = matrix_room_send_state_event_finish(MATRIX_ROOM(source), result, &error);
	if (event_id == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_boolean(task, TRUE);
}

/*
 * child_task:
 *
 * The checks adding and removing share: a real room, a space, the power
 * to send m.space.child (LATTICE_ERROR_DENIED otherwise, nothing sent)
 * and a valid child id.  Returns the task, or NULL once it was answered.
 */
static GTask *
child_task(
	LatticeRoom         *self,
	const gchar         *child_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixRoom *room;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_room_action_finish);
	room = lattice_room_get_matrix_room_internal(self);
	if (room == NULL)
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                        "the offline demo cannot change spaces");
	else if (!matrix_room_is_space(room))
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this room is not a space");
	else if (!lattice_room_can(self, LATTICE_ROOM_PERMISSION_MANAGE_SPACE))
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                        "you may not change the rooms of this space");
	else if (child_id == NULL || !matrix_id_is_valid_room_id(child_id))
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a room id");
	else
		return task;
	g_object_unref(task);
	return NULL;
}

/**
 * lattice_room_add_space_child_async: (finish-func action_finish)
 * @self: a #LatticeRoom that is a space
 * @child_id: the room id to add
 * @via: (nullable) (array zero-terminated=1): servers that know the
 *   room; %NULL uses the room id's own server (the account's, for an id
 *   without one: room version 12)
 * @suggested: suggest the room to the space's members
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Adds a room to the space (an m.space.child state event).  Refused with
 * %LATTICE_ERROR_DENIED, before anything is sent, without the power to
 * change the space; %LATTICE_ERROR_INVALID for a bad id or server list.
 */
void
lattice_room_add_space_child_async(
	LatticeRoom         *self,
	const gchar         *child_id,
	const gchar * const *via,
	gboolean             suggested,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	g_autoptr(JsonObject) content = NULL;
	JsonArray *servers;
	guint i;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "add_child",
	                                "text", 's', child_id,
	                                "via", 'v', via,
	                                "on", 'b', suggested, NULL))
		return;
	task = child_task(self, child_id, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!via_valid(via) || (via != NULL && via[0] == NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "invalid server list");
		g_object_unref(task);
		return;
	}
	servers = json_array_new();
	if (via != NULL)
	{
		for (i = 0; via[i] != NULL; i++)
			json_array_add_string_element(servers, via[i]);
	}
	else
	{
		g_autofree gchar *server = space_child_via(lattice_room_get_account_internal(self), child_id);

		if (server == NULL)
		{
			json_array_unref(servers);
			g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no server to reach the room by");
			g_object_unref(task);
			return;
		}
		json_array_add_string_element(servers, server);
	}
	content = json_object_new();
	json_object_set_array_member(content, "via", servers);
	if (suggested)
		json_object_set_boolean_member(content, "suggested", TRUE);
	matrix_room_send_state_event_async(lattice_room_get_matrix_room_internal(self), "m.space.child", child_id,
	                                   content, cancellable, on_child_sent, task);
}

/**
 * lattice_room_remove_space_child_async: (finish-func action_finish)
 * @self: a #LatticeRoom that is a space
 * @child_id: the room id to remove
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_room_action_finish()
 * @user_data: data for @callback
 *
 * Removes a room from the space (an empty m.space.child content), with
 * the same checks as lattice_room_add_space_child_async().
 */
void
lattice_room_remove_space_child_async(
	LatticeRoom         *self,
	const gchar         *child_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	g_autoptr(JsonObject) content = NULL;

	g_return_if_fail(LATTICE_IS_ROOM(self));
	if (lattice_remote_ask_internal(lattice_room_get_account_internal(self), self, lattice_room_action_finish, NULL, NULL, cancellable, callback, user_data,
	                                "room.action",
	                                "room", 's', lattice_room_get_room_id(self),
	                                "action", 's', "remove_child",
	                                "text", 's', child_id, NULL))
		return;
	task = child_task(self, child_id, cancellable, callback, user_data);
	if (task == NULL)
		return;
	content = json_object_new();
	matrix_room_send_state_event_async(lattice_room_get_matrix_room_internal(self), "m.space.child", child_id,
	                                   content, cancellable, on_child_sent, task);
}
