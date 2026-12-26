/* lattice-held.c - messages an earlier run did not send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the user sent and lattice could not deliver before it ended is
 * kept by matrix-glib and *held* at the next start: shown as failed,
 * never sent by itself.  A LatticeHeldRoom is one room with such
 * messages: how many, and how many of them the homeserver may have
 * already.  The account lists them (lattice_account_get_held_rooms()); the
 * bridge fills the list, or, for a client of the daemon, its state does.
 * The messages themselves are rows of the room's timeline
 * (#LatticeTimelineItem:held); no text of theirs is here.
 */

#include "lattice.h"
#include "model/lattice-held-private.h"
#include "ipc/lattice-ipc-private.h"

struct _LatticeHeldRoom
{
	GObject  parent_instance;
	gchar   *room_id;
	guint    n_messages;
	guint    n_maybe_sent;
};

G_DEFINE_FINAL_TYPE(LatticeHeldRoom, lattice_held_room, G_TYPE_OBJECT)

/**
 * lattice_held_state_get_type:
 *
 * Registers #LatticeHeldState.
 *
 * Returns: the #GType of #LatticeHeldState
 */
GType
lattice_held_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_HELD_STATE_NONE, "LATTICE_HELD_STATE_NONE", "none" },
		{ LATTICE_HELD_STATE_UNSENT, "LATTICE_HELD_STATE_UNSENT", "unsent" },
		{ LATTICE_HELD_STATE_MAYBE_SENT, "LATTICE_HELD_STATE_MAYBE_SENT", "maybe-sent" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeHeldState"), values));
	return (GType)type_id;
}

static void
lattice_held_room_finalize(
	GObject *object
){
	g_free(LATTICE_HELD_ROOM(object)->room_id);
	G_OBJECT_CLASS(lattice_held_room_parent_class)->finalize(object);
}

static void
lattice_held_room_class_init(
	LatticeHeldRoomClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_held_room_finalize;
}

static void
lattice_held_room_init(
	LatticeHeldRoom *self
){
	(void)self;
}

LatticeHeldRoom *
lattice_held_room_new_internal(
	const gchar *room_id,
	guint        n_messages,
	guint        n_maybe_sent
){
	LatticeHeldRoom *self = g_object_new(LATTICE_TYPE_HELD_ROOM, NULL);

	self->room_id = g_strdup(room_id);
	self->n_messages = n_messages;
	self->n_maybe_sent = MIN(n_maybe_sent, n_messages);
	return self;
}

/**
 * lattice_held_room_get_room_id:
 * @self: a #LatticeHeldRoom
 *
 * Returns: the room's id
 */
const gchar *
lattice_held_room_get_room_id(
	LatticeHeldRoom *self
){
	g_return_val_if_fail(LATTICE_IS_HELD_ROOM(self), NULL);
	return self->room_id;
}

/**
 * lattice_held_room_get_n_messages:
 * @self: a #LatticeHeldRoom
 *
 * Returns: how many messages wait there for the user
 */
guint
lattice_held_room_get_n_messages(
	LatticeHeldRoom *self
){
	g_return_val_if_fail(LATTICE_IS_HELD_ROOM(self), 0);
	return self->n_messages;
}

/**
 * lattice_held_room_get_n_maybe_sent:
 * @self: a #LatticeHeldRoom
 *
 * Returns: how many of them may have been sent already
 *   (%LATTICE_HELD_STATE_MAYBE_SENT)
 */
guint
lattice_held_room_get_n_maybe_sent(
	LatticeHeldRoom *self
){
	g_return_val_if_fail(LATTICE_IS_HELD_ROOM(self), 0);
	return self->n_maybe_sent;
}

/**
 * lattice_held_room_describe:
 * @self: a #LatticeHeldRoom
 *
 * One sentence for the user, the same in every frontend: "2 messages were
 * not sent before lattice closed; 1 of them may have been sent already".
 *
 * Returns: (transfer full): the sentence, plain text
 */
gchar *
lattice_held_room_describe(
	LatticeHeldRoom *self
){
	g_return_val_if_fail(LATTICE_IS_HELD_ROOM(self), NULL);
	if (self->n_messages == 1)
		return g_strdup(self->n_maybe_sent == 1
		                ? "1 message was being sent when lattice closed; it may have been sent already"
		                : "1 message was not sent before lattice closed");
	if (self->n_maybe_sent > 0)
		return g_strdup_printf("%u messages were not sent before lattice closed; %u of them may have been sent already",
		                       self->n_messages, self->n_maybe_sent);
	return g_strdup_printf("%u messages were not sent before lattice closed", self->n_messages);
}

/* ── the daemon's description ────────────────────────────────────────── */

JsonArray *
lattice_held_rooms_to_json_internal(
	GListModel *rooms
){
	JsonArray *array = json_array_new();
	guint i;

	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(rooms, i);
		JsonObject *object = json_object_new();

		json_object_set_string_member(object, "room", room->room_id);
		json_object_set_int_member(object, "messages", room->n_messages);
		json_object_set_int_member(object, "maybe_sent", room->n_maybe_sent);
		json_array_add_object_element(array, object);
	}
	return array;
}

/* What is not a room with a count is left out. */
GPtrArray *
lattice_held_rooms_from_json_internal(
	JsonArray *array
){
	GPtrArray *rooms = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		JsonObject *object;
		gint64 messages;
		gint64 maybe;

		if (!JSON_NODE_HOLDS_OBJECT(node))
			continue;
		object = json_node_get_object(node);
		messages = lattice_ipc_get_int(object, "messages", 0);
		maybe = lattice_ipc_get_int(object, "maybe_sent", 0);
		if (lattice_ipc_get_string(object, "room") == NULL || messages < 1)
			continue;
		g_ptr_array_add(rooms, lattice_held_room_new_internal(lattice_ipc_get_string(object, "room"),
		                                                      (guint)MIN(messages, G_MAXINT),
		                                                      (guint)CLAMP(maybe, 0, G_MAXINT)));
	}
	return rooms;
}

gboolean
lattice_held_rooms_update_internal(
	GListStore *store,
	GPtrArray  *rooms
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(store));
	gboolean same = n == rooms->len;
	guint i;

	for (i = 0; same && i < n; i++)
	{
		g_autoptr(LatticeHeldRoom) old = g_list_model_get_item(G_LIST_MODEL(store), i);
		LatticeHeldRoom *new_room = rooms->pdata[i];

		same = g_strcmp0(old->room_id, new_room->room_id) == 0 && old->n_messages == new_room->n_messages &&
		       old->n_maybe_sent == new_room->n_maybe_sent;
	}
	if (same)
		return FALSE;
	g_list_store_splice(store, 0, n, rooms->pdata, rooms->len);
	return TRUE;
}
