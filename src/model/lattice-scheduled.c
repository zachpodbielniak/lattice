/* lattice-scheduled.c - messages to be sent later
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeScheduledMessage is what "send later" keeps: the message as the
 * composer prepared it (body, formatted body, kind, reply, thread,
 * mentions), the room, the time, and where it waits: on the homeserver
 * (MSC4140, a delay_id) or here (sent by lattice when the time comes, if
 * it runs).  The bridge owns the list (lattice-bridge-scheduled.c) and
 * keeps it in the account's encrypted store; frontends read it through
 * lattice_app_get_scheduled_messages().  The JSON below is that store's
 * format, bounded and checked when read back.
 */

#include "lattice.h"
#include "lattice-scheduled-private.h"
#include "util/lattice-when.h"

#include <string.h>

struct _LatticeScheduledMessage
{
	GObject                 parent_instance;
	gchar                  *id;
	gchar                  *room_id;
	gint64                  send_at;       /* unix ms */
	gchar                  *body;
	gchar                  *formatted_body;
	LatticeTimelineItemKind kind;
	gchar                  *reply_to;
	gchar                  *thread_root;
	GStrv                   mentions;
	gchar                  *delay_id;      /* on the server, or NULL */
	LatticeScheduledState   state;
	gchar                  *error;
};

G_DEFINE_FINAL_TYPE(LatticeScheduledMessage, lattice_scheduled_message, G_TYPE_OBJECT)

/**
 * lattice_scheduled_state_get_type:
 *
 * Registers #LatticeScheduledState.
 *
 * Returns: the #GType of #LatticeScheduledState
 */
GType
lattice_scheduled_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ LATTICE_SCHEDULED_STATE_WAITING, "LATTICE_SCHEDULED_STATE_WAITING", "waiting" },
		{ LATTICE_SCHEDULED_STATE_OVERDUE, "LATTICE_SCHEDULED_STATE_OVERDUE", "overdue" },
		{ LATTICE_SCHEDULED_STATE_SENDING, "LATTICE_SCHEDULED_STATE_SENDING", "sending" },
		{ LATTICE_SCHEDULED_STATE_FAILED, "LATTICE_SCHEDULED_STATE_FAILED", "failed" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeScheduledState"), values));
	return (GType)type_id;
}

static void
lattice_scheduled_message_finalize(
	GObject *object
){
	LatticeScheduledMessage *self = LATTICE_SCHEDULED_MESSAGE(object);

	g_free(self->id);
	g_free(self->room_id);
	g_free(self->body);
	g_free(self->formatted_body);
	g_free(self->reply_to);
	g_free(self->thread_root);
	g_strfreev(self->mentions);
	g_free(self->delay_id);
	g_free(self->error);
	G_OBJECT_CLASS(lattice_scheduled_message_parent_class)->finalize(object);
}

static void
lattice_scheduled_message_class_init(
	LatticeScheduledMessageClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_scheduled_message_finalize;
}

static void
lattice_scheduled_message_init(
	LatticeScheduledMessage *self
){
	self->kind = LATTICE_TIMELINE_ITEM_KIND_TEXT;
}

/* ── internal (lattice-scheduled-private.h) ──────────────────────────── */

LatticeScheduledMessage *
lattice_scheduled_message_new_internal(
	const gchar             *room_id,
	gint64                   send_at,
	LatticeTimelineItemKind  kind,
	const gchar             *body,
	const gchar             *formatted_body,
	const gchar             *reply_to,
	const gchar             *thread_root,
	const gchar * const     *mentions
){
	LatticeScheduledMessage *self = g_object_new(LATTICE_TYPE_SCHEDULED_MESSAGE, NULL);

	self->id = g_uuid_string_random();
	self->room_id = g_strdup(room_id);
	self->send_at = send_at;
	self->kind = kind;
	self->body = g_strdup(body != NULL ? body : "");
	self->formatted_body = g_strdup(formatted_body);
	self->reply_to = g_strdup(reply_to);
	self->thread_root = g_strdup(thread_root);
	self->mentions = mentions != NULL ? g_strdupv((gchar **)mentions) : NULL;
	return self;
}

void
lattice_scheduled_message_set_delay_id_internal(
	LatticeScheduledMessage *self,
	const gchar             *delay_id
){
	g_free(self->delay_id);
	self->delay_id = g_strdup(delay_id);
}

const gchar *
lattice_scheduled_message_get_delay_id_internal(
	LatticeScheduledMessage *self
){
	return self->delay_id;
}

void
lattice_scheduled_message_set_state_internal(
	LatticeScheduledMessage *self,
	LatticeScheduledState    state,
	const gchar             *error
){
	self->state = state;
	g_free(self->error);
	self->error = g_strdup(error);
}

/* One message as the store keeps it. */
JsonObject *
lattice_scheduled_message_to_json_internal(
	LatticeScheduledMessage *self
){
	JsonObject *o = json_object_new();

	json_object_set_string_member(o, "id", self->id);
	json_object_set_string_member(o, "room_id", self->room_id);
	json_object_set_int_member(o, "send_at", self->send_at);
	json_object_set_int_member(o, "kind", self->kind);
	json_object_set_string_member(o, "body", self->body);
	if (self->formatted_body != NULL)
		json_object_set_string_member(o, "formatted_body", self->formatted_body);
	if (self->reply_to != NULL)
		json_object_set_string_member(o, "reply_to", self->reply_to);
	if (self->thread_root != NULL)
		json_object_set_string_member(o, "thread_root", self->thread_root);
	if (self->mentions != NULL)
	{
		JsonArray *a = json_array_new();
		guint i;

		for (i = 0; self->mentions[i] != NULL; i++)
			json_array_add_string_element(a, self->mentions[i]);
		json_object_set_array_member(o, "mentions", a);
	}
	if (self->delay_id != NULL)
		json_object_set_string_member(o, "delay_id", self->delay_id);
	if (self->state == LATTICE_SCHEDULED_STATE_FAILED)
	{
		json_object_set_boolean_member(o, "failed", TRUE);
		if (self->error != NULL)
			json_object_set_string_member(o, "error", self->error);
	}
	return o;
}

/* a string member of at most @max bytes, or NULL */
static const gchar *
bounded(
	JsonObject  *o,
	const gchar *name,
	gsize        max
){
	JsonNode *node = json_object_get_member(o, name);
	const gchar *s;

	if (node == NULL || !JSON_NODE_HOLDS_VALUE(node) || json_node_get_value_type(node) != G_TYPE_STRING)
		return NULL;
	s = json_node_get_string(node);
	return strlen(s) <= max && g_utf8_validate(s, -1, NULL) ? s : NULL;
}

/* One message back from the store; NULL when damaged. */
LatticeScheduledMessage *
lattice_scheduled_message_from_json_internal(
	JsonObject *o
){
	g_autoptr(LatticeScheduledMessage) self = NULL;
	g_autoptr(GStrvBuilder) mentions = NULL;
	const gchar *id = bounded(o, "id", 64);
	const gchar *room_id = bounded(o, "room_id", 255);
	const gchar *body = bounded(o, "body", 65536);
	JsonNode *node;
	gint64 kind;

	if (id == NULL || room_id == NULL || body == NULL || !json_object_has_member(o, "send_at"))
		return NULL;
	kind = json_object_get_int_member_with_default(o, "kind", LATTICE_TIMELINE_ITEM_KIND_TEXT);
	if (kind != LATTICE_TIMELINE_ITEM_KIND_TEXT && kind != LATTICE_TIMELINE_ITEM_KIND_EMOTE &&
	    kind != LATTICE_TIMELINE_ITEM_KIND_NOTICE)
		return NULL;
	node = json_object_get_member(o, "mentions");
	if (node != NULL && JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *a = json_node_get_array(node);
		guint i;

		mentions = g_strv_builder_new();
		for (i = 0; i < MIN(json_array_get_length(a), 100); i++)
		{
			JsonNode *e = json_array_get_element(a, i);

			if (JSON_NODE_HOLDS_VALUE(e) && json_node_get_value_type(e) == G_TYPE_STRING &&
			    strlen(json_node_get_string(e)) <= 255)
				g_strv_builder_add(mentions, json_node_get_string(e));
		}
	}
	self = g_object_new(LATTICE_TYPE_SCHEDULED_MESSAGE, NULL);
	self->id = g_strdup(id);
	self->room_id = g_strdup(room_id);
	self->send_at = json_object_get_int_member(o, "send_at");
	self->kind = (LatticeTimelineItemKind)kind;
	self->body = g_strdup(body);
	self->formatted_body = g_strdup(bounded(o, "formatted_body", 131072));
	self->reply_to = g_strdup(bounded(o, "reply_to", 255));
	self->thread_root = g_strdup(bounded(o, "thread_root", 255));
	self->mentions = mentions != NULL ? g_strv_builder_end(mentions) : NULL;
	self->delay_id = g_strdup(bounded(o, "delay_id", 255));
	if (json_object_get_boolean_member_with_default(o, "failed", FALSE))
	{
		self->state = LATTICE_SCHEDULED_STATE_FAILED;
		self->error = g_strdup(bounded(o, "error", 1024));
	}
	return g_steal_pointer(&self);
}

/* ── public ──────────────────────────────────────────────────────────── */

/**
 * lattice_scheduled_message_get_id:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: lattice's id for it (for lattice_app_send_scheduled_now() and
 *   lattice_app_cancel_scheduled())
 */
const gchar *
lattice_scheduled_message_get_id(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->id;
}

/**
 * lattice_scheduled_message_get_room_id:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: the room it goes to
 */
const gchar *
lattice_scheduled_message_get_room_id(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->room_id;
}

/**
 * lattice_scheduled_message_get_send_at:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: when it is sent, in milliseconds since the Unix epoch
 */
gint64
lattice_scheduled_message_get_send_at(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), 0);
	return self->send_at;
}

/**
 * lattice_scheduled_message_get_body:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: the plain text
 */
const gchar *
lattice_scheduled_message_get_body(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->body;
}

/**
 * lattice_scheduled_message_get_formatted_body:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: (nullable): the HTML the composer rendered, or %NULL
 */
const gchar *
lattice_scheduled_message_get_formatted_body(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->formatted_body;
}

/**
 * lattice_scheduled_message_get_kind:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: %LATTICE_TIMELINE_ITEM_KIND_TEXT, _EMOTE (/me) or _NOTICE
 */
LatticeTimelineItemKind
lattice_scheduled_message_get_kind(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), LATTICE_TIMELINE_ITEM_KIND_TEXT);
	return self->kind;
}

/**
 * lattice_scheduled_message_get_reply_to:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: (nullable): the message it replies to
 */
const gchar *
lattice_scheduled_message_get_reply_to(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->reply_to;
}

/**
 * lattice_scheduled_message_get_thread_root:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: (nullable): the thread it goes to
 */
const gchar *
lattice_scheduled_message_get_thread_root(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->thread_root;
}

/**
 * lattice_scheduled_message_get_mentions:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: (nullable) (array zero-terminated=1): the people it mentions
 */
const gchar * const *
lattice_scheduled_message_get_mentions(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return (const gchar * const *)self->mentions;
}

/**
 * lattice_scheduled_message_get_on_server:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: %TRUE when the homeserver holds it (sent even while lattice is
 *   closed); %FALSE when lattice keeps it (sent only while lattice runs)
 */
gboolean
lattice_scheduled_message_get_on_server(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), FALSE);
	return self->delay_id != NULL;
}

/**
 * lattice_scheduled_message_get_state:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: the #LatticeScheduledState
 */
LatticeScheduledState
lattice_scheduled_message_get_state(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), LATTICE_SCHEDULED_STATE_WAITING);
	return self->state;
}

/**
 * lattice_scheduled_message_get_error:
 * @self: a #LatticeScheduledMessage
 *
 * Returns: (nullable): why it failed, for %LATTICE_SCHEDULED_STATE_FAILED
 */
const gchar *
lattice_scheduled_message_get_error(
	LatticeScheduledMessage *self
){
	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	return self->error;
}

/**
 * lattice_scheduled_message_describe:
 * @self: a #LatticeScheduledMessage
 *
 * One line for lists: "tomorrow 09:00 · on the server · good morning",
 * with "due while lattice was closed" or the error when there is one.
 *
 * Returns: (transfer full): the line
 */
gchar *
lattice_scheduled_message_describe(
	LatticeScheduledMessage *self
){
	g_autoptr(GDateTime) now = NULL;
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *text = NULL;
	const gchar *where;

	g_return_val_if_fail(LATTICE_IS_SCHEDULED_MESSAGE(self), NULL);
	now = g_date_time_new_now_local();
	at = g_date_time_new_from_unix_local(self->send_at / 1000);
	when = at != NULL ? lattice_when_describe(at, now) : g_strdup("?");
	text = g_utf8_substring(self->body, 0, MIN(g_utf8_strlen(self->body, -1), 80));
	g_strdelimit(text, "\n\r\t", ' ');
	switch (self->state)
	{
	case LATTICE_SCHEDULED_STATE_OVERDUE:
		where = "due while lattice was closed";
		break;
	case LATTICE_SCHEDULED_STATE_SENDING:
		where = "sending";
		break;
	case LATTICE_SCHEDULED_STATE_FAILED:
		where = self->error != NULL ? self->error : "not sent";
		break;
	case LATTICE_SCHEDULED_STATE_WAITING:
	default:
		where = self->delay_id != NULL ? "on the server" : "kept by lattice";
		break;
	}
	return g_strdup_printf("%s \xc2\xb7 %s \xc2\xb7 %s", when, where, text);
}
