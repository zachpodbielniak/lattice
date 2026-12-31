/* lattice-ipc-codec.c - lattice's plain data as JSON and back
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What crosses the daemon's socket is the data the models are fed with
 * (LatticeEventData, LatticeRoomData, ...), one JSON object each, with
 * absent members for what is NULL, zero or FALSE.  Enums are their nicks,
 * so another program can read a message without this library.
 *
 * Every reader takes anything: a member that is missing or has another
 * type counts as absent, an unknown nick as the default, and text that is
 * not what it should be is dropped.  Untrusted content (message bodies,
 * formatted bodies) stays untrusted on the way: it is sanitized where it is
 * drawn, by the client's own models, exactly as without a daemon.
 */

#include "lattice.h"
#include "game/lattice-game-private.h"
#include "ipc/lattice-ipc-private.h"
#include "model/lattice-room-list-item-private.h"

#include <string.h>

/* the most samples of a voice message's waveform */
#define MAX_WAVEFORM (1024)

/* ── reading and writing members ─────────────────────────────────────── */

static JsonNode *
member(
	JsonObject   *object,
	const gchar  *name,
	JsonNodeType  type
){
	JsonNode *node = object != NULL ? json_object_get_member(object, name) : NULL;

	return node != NULL && json_node_get_node_type(node) == type ? node : NULL;
}

const gchar *
lattice_ipc_get_string(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = member(object, name, JSON_NODE_VALUE);

	return node != NULL && json_node_get_value_type(node) == G_TYPE_STRING ? json_node_get_string(node) : NULL;
}

gint64
lattice_ipc_get_int(
	JsonObject  *object,
	const gchar *name,
	gint64       fallback
){
	JsonNode *node = member(object, name, JSON_NODE_VALUE);

	return node != NULL && json_node_get_value_type(node) == G_TYPE_INT64 ? json_node_get_int(node) : fallback;
}

gboolean
lattice_ipc_get_bool(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = member(object, name, JSON_NODE_VALUE);

	return node != NULL && json_node_get_value_type(node) == G_TYPE_BOOLEAN && json_node_get_boolean(node);
}

gdouble
lattice_ipc_get_double(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = member(object, name, JSON_NODE_VALUE);

	if (node == NULL ||
	    (json_node_get_value_type(node) != G_TYPE_DOUBLE && json_node_get_value_type(node) != G_TYPE_INT64))
		return 0;
	return json_node_get_double(node);
}

JsonObject *
lattice_ipc_get_object(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = member(object, name, JSON_NODE_OBJECT);

	return node != NULL ? json_node_get_object(node) : NULL;
}

JsonArray *
lattice_ipc_get_array(
	JsonObject  *object,
	const gchar *name
){
	JsonNode *node = member(object, name, JSON_NODE_ARRAY);

	return node != NULL ? json_node_get_array(node) : NULL;
}

/* The strings of array @name (others are skipped), or NULL without one. */
gchar **
lattice_ipc_get_strv(
	JsonObject  *object,
	const gchar *name
){
	JsonArray *array = lattice_ipc_get_array(object, name);
	GPtrArray *found;
	guint i;

	if (array == NULL)
		return NULL;
	found = g_ptr_array_new();
	for (i = 0; i < json_array_get_length(array); i++)
	{
		JsonNode *node = json_array_get_element(array, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			g_ptr_array_add(found, g_strdup(json_node_get_string(node)));
	}
	g_ptr_array_add(found, NULL);
	return (gchar **)g_ptr_array_free(found, FALSE);
}

void
lattice_ipc_set_string(
	JsonObject  *object,
	const gchar *name,
	const gchar *value
){
	/* JSON is UTF-8; what is not has no business in a message */
	if (value != NULL && g_utf8_validate(value, -1, NULL))
		json_object_set_string_member(object, name, value);
}

void
lattice_ipc_set_strv(
	JsonObject          *object,
	const gchar         *name,
	const gchar * const *value
){
	JsonArray *array;
	guint i;

	if (value == NULL)
		return;
	array = json_array_new();
	for (i = 0; value[i] != NULL; i++)
	{
		if (g_utf8_validate(value[i], -1, NULL))
			json_array_add_string_element(array, value[i]);
	}
	json_object_set_array_member(object, name, array);
}

void
lattice_ipc_set_enum(
	JsonObject  *object,
	const gchar *name,
	GType        type,
	gint         value
){
	if (G_TYPE_IS_FLAGS(type))
	{
		GFlagsClass *klass = g_type_class_ref(type);
		JsonArray *array = json_array_new();
		guint i;

		for (i = 0; i < klass->n_values; i++)
		{
			if (klass->values[i].value != 0 && ((guint)value & klass->values[i].value) == klass->values[i].value)
				json_array_add_string_element(array, klass->values[i].value_nick);
		}
		json_object_set_array_member(object, name, array);
		g_type_class_unref(klass);
	}
	else
	{
		GEnumClass *klass = g_type_class_ref(type);
		GEnumValue *found = g_enum_get_value(klass, value);

		if (found != NULL)
			json_object_set_string_member(object, name, found->value_nick);
		g_type_class_unref(klass);
	}
}

gint
lattice_ipc_get_enum(
	JsonObject  *object,
	const gchar *name,
	GType        type,
	gint         fallback
){
	gint value = fallback;

	if (G_TYPE_IS_FLAGS(type))
	{
		g_auto(GStrv) nicks = lattice_ipc_get_strv(object, name);
		GFlagsClass *klass;
		guint i;

		if (nicks == NULL)
			return fallback;
		klass = g_type_class_ref(type);
		value = 0;
		for (i = 0; nicks[i] != NULL; i++)
		{
			GFlagsValue *found = g_flags_get_value_by_nick(klass, nicks[i]);

			if (found != NULL)
				value |= (gint)found->value;
		}
		g_type_class_unref(klass);
	}
	else
	{
		const gchar *nick = lattice_ipc_get_string(object, name);
		GEnumClass *klass;
		GEnumValue *found;

		if (nick == NULL)
			return fallback;
		klass = g_type_class_ref(type);
		found = g_enum_get_value_by_nick(klass, nick);
		if (found != NULL)
			value = found->value;
		g_type_class_unref(klass);
	}
	return value;
}

/* ── structs, by table ───────────────────────────────────────────────── */

typedef enum
{
	FIELD_STRING,
	FIELD_STRV,
	FIELD_BOOLEAN,
	FIELD_UINT,
	FIELD_INT64,
	FIELD_UINT64,
	FIELD_ENUM     /* and flags */
} FieldKind;

typedef struct
{
	const gchar *name;
	FieldKind    kind;
	gsize        offset;
	GType      (*type)(void);
} Field;

#define EVENT_FIELD(name, kind) { #name, kind, G_STRUCT_OFFSET(LatticeEventData, name), NULL }
#define EVENT_ENUM(name, type)  { #name, FIELD_ENUM, G_STRUCT_OFFSET(LatticeEventData, name), type }

static const Field event_fields[] = {
	EVENT_FIELD(event_id, FIELD_STRING),
	EVENT_FIELD(txn_id, FIELD_STRING),
	EVENT_FIELD(sender, FIELD_STRING),
	EVENT_FIELD(sender_name, FIELD_STRING),
	EVENT_FIELD(avatar_mxc, FIELD_STRING),
	EVENT_FIELD(timestamp_ms, FIELD_INT64),
	EVENT_ENUM(kind, lattice_timeline_item_kind_get_type),
	EVENT_FIELD(body, FIELD_STRING),
	EVENT_FIELD(formatted_body, FIELD_STRING),
	EVENT_FIELD(reply_to, FIELD_STRING),
	EVENT_FIELD(thread_root, FIELD_STRING),
	EVENT_ENUM(relation, lattice_event_relation_get_type),
	EVENT_FIELD(relates_to, FIELD_STRING),
	EVENT_FIELD(reaction_key, FIELD_STRING),
	EVENT_FIELD(reaction_shortcode, FIELD_STRING),
	EVENT_FIELD(media_mxc, FIELD_STRING),
	EVENT_FIELD(media_mimetype, FIELD_STRING),
	EVENT_FIELD(media_size, FIELD_UINT64),
	EVENT_FIELD(media_width, FIELD_UINT),
	EVENT_FIELD(media_height, FIELD_UINT),
	EVENT_FIELD(media_blurhash, FIELD_STRING),
	EVENT_FIELD(media_filename, FIELD_STRING),
	EVENT_FIELD(encrypted, FIELD_BOOLEAN),
	EVENT_ENUM(verification, lattice_verification_get_type),
	EVENT_FIELD(verification_detail, FIELD_STRING),
	EVENT_FIELD(geo_uri, FIELD_STRING),
	EVENT_FIELD(mentions, FIELD_STRV),
	EVENT_FIELD(voice, FIELD_BOOLEAN),
	EVENT_FIELD(audio_duration_ms, FIELD_INT64),
	EVENT_FIELD(forward_room_id, FIELD_STRING),
	EVENT_FIELD(forward_event_id, FIELD_STRING),
	EVENT_FIELD(cleartext_warning, FIELD_BOOLEAN),
};

#define ROOM_FIELD(name, kind) { #name, kind, G_STRUCT_OFFSET(LatticeRoomData, name), NULL }

static const Field room_fields[] = {
	ROOM_FIELD(room_id, FIELD_STRING),
	ROOM_FIELD(name, FIELD_STRING),
	ROOM_FIELD(canonical_alias, FIELD_STRING),
	ROOM_FIELD(avatar_mxc, FIELD_STRING),
	ROOM_FIELD(topic, FIELD_STRING),
	ROOM_FIELD(last_message, FIELD_STRING),
	ROOM_FIELD(last_activity_ms, FIELD_INT64),
	ROOM_FIELD(unread_count, FIELD_UINT),
	ROOM_FIELD(highlight_count, FIELD_UINT),
	{ "flags", FIELD_ENUM, G_STRUCT_OFFSET(LatticeRoomData, flags), lattice_room_flags_get_type },
	ROOM_FIELD(spaces, FIELD_STRV),
	ROOM_FIELD(tags, FIELD_STRV),
};

static void
fields_to_json(
	const Field   *fields,
	guint          n_fields,
	gconstpointer  data,
	JsonObject    *object
){
	guint i;

	for (i = 0; i < n_fields; i++)
	{
		const Field *f = &fields[i];
		gconstpointer at = G_STRUCT_MEMBER_P(data, f->offset);

		switch (f->kind)
		{
		case FIELD_STRING:
			lattice_ipc_set_string(object, f->name, *(gchar * const *)at);
			break;
		case FIELD_STRV:
			lattice_ipc_set_strv(object, f->name, *(const gchar * const * const *)at);
			break;
		case FIELD_BOOLEAN:
			if (*(const gboolean *)at)
				json_object_set_boolean_member(object, f->name, TRUE);
			break;
		case FIELD_UINT:
			if (*(const guint *)at != 0)
				json_object_set_int_member(object, f->name, *(const guint *)at);
			break;
		case FIELD_INT64:
			if (*(const gint64 *)at != 0)
				json_object_set_int_member(object, f->name, *(const gint64 *)at);
			break;
		case FIELD_UINT64:
			if (*(const guint64 *)at != 0)
				json_object_set_int_member(object, f->name, (gint64)MIN(*(const guint64 *)at, G_MAXINT64));
			break;
		case FIELD_ENUM:
			if (*(const gint *)at != 0)
				lattice_ipc_set_enum(object, f->name, f->type(), *(const gint *)at);
			break;
		default:
			break;
		}
	}
}

static void
fields_from_json(
	const Field *fields,
	guint        n_fields,
	JsonObject  *object,
	gpointer     data
){
	guint i;

	for (i = 0; i < n_fields; i++)
	{
		const Field *f = &fields[i];
		gpointer at = G_STRUCT_MEMBER_P(data, f->offset);

		switch (f->kind)
		{
		case FIELD_STRING:
			g_free(*(gchar **)at);
			*(gchar **)at = g_strdup(lattice_ipc_get_string(object, f->name));
			break;
		case FIELD_STRV:
			g_strfreev(*(gchar ***)at);
			*(gchar ***)at = lattice_ipc_get_strv(object, f->name);
			break;
		case FIELD_BOOLEAN:
			*(gboolean *)at = lattice_ipc_get_bool(object, f->name);
			break;
		case FIELD_UINT:
			*(guint *)at = (guint)CLAMP(lattice_ipc_get_int(object, f->name, 0), 0, G_MAXUINT);
			break;
		case FIELD_INT64:
			*(gint64 *)at = lattice_ipc_get_int(object, f->name, 0);
			break;
		case FIELD_UINT64:
			*(guint64 *)at = (guint64)MAX(lattice_ipc_get_int(object, f->name, 0), 0);
			break;
		case FIELD_ENUM:
			*(gint *)at = lattice_ipc_get_enum(object, f->name, f->type(), 0);
			break;
		default:
			break;
		}
	}
}

/* ── events ──────────────────────────────────────────────────────────── */

JsonObject *
lattice_ipc_event_to_json(
	const LatticeEventData *data
){
	JsonObject *object = json_object_new();

	fields_to_json(event_fields, G_N_ELEMENTS(event_fields), data, object);
	if (data->waveform != NULL && data->n_waveform > 0)
	{
		JsonArray *samples = json_array_new();
		guint i;

		for (i = 0; i < MIN(data->n_waveform, MAX_WAVEFORM); i++)
			json_array_add_int_element(samples, data->waveform[i]);
		json_object_set_array_member(object, "waveform", samples);
	}
	return object;
}

LatticeEventData *
lattice_ipc_event_from_json(
	JsonObject *object
){
	LatticeEventData *data;
	JsonArray *samples;

	if (object == NULL)
		return NULL;
	data = lattice_event_data_new(NULL, NULL, 0, (LatticeTimelineItemKind)0);
	fields_from_json(event_fields, G_N_ELEMENTS(event_fields), object, data);
	samples = lattice_ipc_get_array(object, "waveform");
	if (samples != NULL)
	{
		guint n = MIN(json_array_get_length(samples), MAX_WAVEFORM);
		g_autofree guint16 *waveform = g_new0(guint16, MAX(n, 1));
		guint i;

		for (i = 0; i < n; i++)
		{
			JsonNode *node = json_array_get_element(samples, i);

			if (JSON_NODE_HOLDS_VALUE(node))
				waveform[i] = (guint16)CLAMP(json_node_get_int(node), 0, 1024);
		}
		/* sets the duration and the voice mark as well: keep what came */
		if (n > 0)
		{
			gboolean voice = data->voice;

			lattice_event_data_set_voice(data, data->audio_duration_ms, waveform, n);
			data->voice = voice;
		}
	}
	return data;
}

/* ── rooms and members ───────────────────────────────────────────────── */

JsonObject *
lattice_ipc_room_to_json(
	LatticeRoomListItem *item
){
	g_autoptr(LatticeRoomData) data = lattice_room_list_item_dup_data_internal(item);
	JsonObject *object = json_object_new();

	fields_to_json(room_fields, G_N_ELEMENTS(room_fields), data, object);
	if (lattice_room_list_item_get_presence(item) != LATTICE_PRESENCE_UNKNOWN)
		lattice_ipc_set_enum(object, "presence", LATTICE_TYPE_PRESENCE,
		                     (gint)lattice_room_list_item_get_presence(item));
	lattice_ipc_set_string(object, "status", lattice_room_list_item_get_status_message(item));
	return object;
}

LatticeRoomData *
lattice_ipc_room_from_json(
	JsonObject *object
){
	LatticeRoomData *data;

	if (lattice_ipc_get_string(object, "room_id") == NULL)
		return NULL;
	data = lattice_room_data_new(NULL, NULL);
	fields_from_json(room_fields, G_N_ELEMENTS(room_fields), object, data);
	return data;
}

JsonObject *
lattice_ipc_member_to_json(
	LatticeMember *m
){
	JsonObject *object = json_object_new();

	lattice_ipc_set_string(object, "user_id", lattice_member_get_user_id(m));
	lattice_ipc_set_string(object, "display_name", lattice_member_get_display_name(m));
	lattice_ipc_set_string(object, "avatar_mxc", lattice_member_get_avatar_mxc(m));
	lattice_ipc_set_enum(object, "membership", LATTICE_TYPE_MEMBERSHIP, (gint)lattice_member_get_membership(m));
	json_object_set_int_member(object, "power_level", lattice_member_get_power_level(m));
	lattice_ipc_set_enum(object, "trust", LATTICE_TYPE_TRUST_LEVEL, (gint)lattice_member_get_trust(m));
	if (lattice_member_get_presence(m) != LATTICE_PRESENCE_UNKNOWN)
	{
		lattice_ipc_set_enum(object, "presence", LATTICE_TYPE_PRESENCE, (gint)lattice_member_get_presence(m));
		json_object_set_int_member(object, "last_active", lattice_member_get_last_active(m));
		lattice_ipc_set_string(object, "status", lattice_member_get_status_message(m));
	}
	return object;
}

LatticeMember *
lattice_ipc_member_from_json(
	JsonObject *object
){
	const gchar *user_id = lattice_ipc_get_string(object, "user_id");
	LatticeMember *m;

	if (user_id == NULL)
		return NULL;
	m = lattice_member_new(user_id, lattice_ipc_get_string(object, "display_name"),
	                       lattice_ipc_get_string(object, "avatar_mxc"));
	lattice_member_set_room_state(m, (LatticeMembership)lattice_ipc_get_enum(object, "membership",
	                              LATTICE_TYPE_MEMBERSHIP, LATTICE_MEMBERSHIP_NONE),
	                              lattice_ipc_get_int(object, "power_level", 0));
	lattice_member_set_trust(m, (LatticeTrustLevel)lattice_ipc_get_enum(object, "trust", LATTICE_TYPE_TRUST_LEVEL, 0));
	lattice_member_set_presence(m, (LatticePresence)lattice_ipc_get_enum(object, "presence", LATTICE_TYPE_PRESENCE,
	                            LATTICE_PRESENCE_UNKNOWN), lattice_ipc_get_int(object, "last_active", 0),
	                            lattice_ipc_get_string(object, "status"));
	return m;
}

/* ── threads and polls ───────────────────────────────────────────────── */

JsonObject *
lattice_ipc_thread_to_json(
	LatticeThread *thread
){
	JsonObject *object = json_object_new();

	lattice_ipc_set_string(object, "root_id", lattice_thread_get_root_id(thread));
	lattice_ipc_set_string(object, "root_sender", lattice_thread_get_root_sender(thread));
	lattice_ipc_set_string(object, "root_preview", lattice_thread_get_root_preview(thread));
	lattice_ipc_set_string(object, "latest_sender", lattice_thread_get_latest_sender(thread));
	lattice_ipc_set_string(object, "latest_preview", lattice_thread_get_latest_preview(thread));
	json_object_set_int_member(object, "latest_ms", lattice_thread_get_latest_timestamp(thread));
	json_object_set_int_member(object, "activity_ms", lattice_thread_get_activity(thread));
	json_object_set_int_member(object, "replies", lattice_thread_get_reply_count(thread));
	json_object_set_int_member(object, "unread", lattice_thread_get_unread_count(thread));
	json_object_set_int_member(object, "highlights", lattice_thread_get_highlight_count(thread));
	json_object_set_boolean_member(object, "participated", lattice_thread_get_participated(thread));
	return object;
}

LatticeThread *
lattice_ipc_thread_from_json(
	JsonObject    *object,
	const gchar   *room_id,
	LatticeThread *thread
){
	const gchar *root_id = lattice_ipc_get_string(object, "root_id");

	if (root_id == NULL)
		return NULL;
	thread = thread != NULL ? g_object_ref(thread) : lattice_thread_new(room_id, root_id);
	lattice_thread_set_root(thread, lattice_ipc_get_string(object, "root_sender"),
	                        lattice_ipc_get_string(object, "root_preview"),
	                        lattice_ipc_get_int(object, "activity_ms", 0));
	lattice_thread_set_summary(thread, (guint)CLAMP(lattice_ipc_get_int(object, "replies", 0), 0, G_MAXINT),
	                           lattice_ipc_get_bool(object, "participated"));
	if (lattice_ipc_get_string(object, "latest_sender") != NULL ||
	    lattice_ipc_get_string(object, "latest_preview") != NULL)
		lattice_thread_set_latest(thread, lattice_ipc_get_string(object, "latest_sender"),
		                          lattice_ipc_get_string(object, "latest_preview"),
		                          lattice_ipc_get_int(object, "latest_ms", 0));
	lattice_thread_set_unread(thread, (guint)CLAMP(lattice_ipc_get_int(object, "unread", 0), 0, G_MAXINT),
	                          (guint)CLAMP(lattice_ipc_get_int(object, "highlights", 0), 0, G_MAXINT));
	return thread;
}

JsonObject *
lattice_ipc_poll_to_json(
	LatticePoll *poll
){
	JsonObject *object = json_object_new();
	JsonArray *answers = json_array_new();
	GListModel *list = lattice_poll_get_answers(poll);
	g_auto(GStrv) own = lattice_poll_dup_own_selections(poll);
	guint i;

	lattice_ipc_set_string(object, "event_id", lattice_poll_get_event_id(poll));
	lattice_ipc_set_string(object, "sender", lattice_poll_get_sender(poll));
	lattice_ipc_set_string(object, "question", lattice_poll_get_question(poll));
	lattice_ipc_set_enum(object, "kind", LATTICE_TYPE_POLL_KIND, (gint)lattice_poll_get_kind(poll));
	json_object_set_int_member(object, "max_selections", lattice_poll_get_max_selections(poll));
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticePollAnswer) answer = g_list_model_get_item(list, i);
		JsonObject *a = json_object_new();

		lattice_ipc_set_string(a, "id", lattice_poll_answer_get_id(answer));
		lattice_ipc_set_string(a, "text", lattice_poll_answer_get_text(answer));
		json_object_set_int_member(a, "count", lattice_poll_answer_get_count(answer));
		json_array_add_object_element(answers, a);
	}
	json_object_set_array_member(object, "answers", answers);
	lattice_ipc_set_strv(object, "own", (const gchar * const *)own);
	json_object_set_int_member(object, "voters", lattice_poll_get_n_voters(poll));
	json_object_set_boolean_member(object, "ended", lattice_poll_get_ended(poll));
	json_object_set_boolean_member(object, "results_visible", lattice_poll_get_results_visible(poll));
	json_object_set_boolean_member(object, "can_end", lattice_poll_get_can_end(poll));
	return object;
}

LatticePoll *
lattice_ipc_poll_from_json(
	JsonObject  *object,
	LatticePoll *poll
){
	JsonArray *answers = lattice_ipc_get_array(object, "answers");
	g_auto(GStrv) own = lattice_ipc_get_strv(object, "own");
	guint i;

	poll = poll != NULL ? g_object_ref(poll)
		: lattice_poll_new(lattice_ipc_get_string(object, "event_id"), lattice_ipc_get_string(object, "sender"),
		                   lattice_ipc_get_string(object, "question"),
		                   (LatticePollKind)lattice_ipc_get_enum(object, "kind", LATTICE_TYPE_POLL_KIND, 0),
		                   (guint)CLAMP(lattice_ipc_get_int(object, "max_selections", 1), 1, LATTICE_POLL_MAX_ANSWERS));
	for (i = 0; answers != NULL && i < MIN(json_array_get_length(answers), LATTICE_POLL_MAX_ANSWERS); i++)
	{
		JsonNode *node = json_array_get_element(answers, i);
		JsonObject *a = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		const gchar *id = lattice_ipc_get_string(a, "id");

		if (id == NULL)
			continue;
		if (lattice_poll_lookup_answer(poll, id) == NULL)
			lattice_poll_add_answer(poll, id, lattice_ipc_get_string(a, "text"));
		lattice_poll_set_answer_count(poll, id, (guint)CLAMP(lattice_ipc_get_int(a, "count", 0), 0, G_MAXINT));
	}
	lattice_poll_set_own_selections(poll, (const gchar * const *)own);
	lattice_poll_set_can_end(poll, lattice_ipc_get_bool(object, "can_end"));
	lattice_poll_set_state(poll, (guint)CLAMP(lattice_ipc_get_int(object, "voters", 0), 0, G_MAXINT),
	                       lattice_ipc_get_bool(object, "ended"), lattice_ipc_get_bool(object, "results_visible"));
	return poll;
}

/* ── changes of a timeline ───────────────────────────────────────────── */

/* in LatticeTimelineOp's order */
static const gchar *const op_names[] = {
	"append", "prepend", "echo", "send_state", "send_failed", "remove_echo", "replace", "remove", "fully_read",
	"receipt", "clear", "thread", "poll", "preview", "game", "held",
};

JsonObject *
lattice_ipc_change_to_json(
	const LatticeTimelineChange *change
){
	JsonObject *object = json_object_new();

	json_object_set_string_member(object, "op", op_names[change->op]);
	if (change->data != NULL)
		json_object_set_object_member(object, "event", lattice_ipc_event_to_json(change->data));
	switch (change->op)
	{
	case LATTICE_TIMELINE_OP_SEND_STATE:
		lattice_ipc_set_string(object, "txn_id", change->id);
		lattice_ipc_set_enum(object, "state", LATTICE_TYPE_SEND_STATE, change->state);
		break;
	case LATTICE_TIMELINE_OP_SEND_FAILED:
		lattice_ipc_set_string(object, "txn_id", change->id);
		lattice_ipc_set_string(object, "reason", change->text);
		break;
	case LATTICE_TIMELINE_OP_HELD:
		lattice_ipc_set_string(object, "txn_id", change->id);
		lattice_ipc_set_enum(object, "held", LATTICE_TYPE_HELD_STATE, change->state);
		break;
	case LATTICE_TIMELINE_OP_REMOVE_ECHO:
		lattice_ipc_set_string(object, "txn_id", change->id);
		break;
	case LATTICE_TIMELINE_OP_REMOVE:
	case LATTICE_TIMELINE_OP_FULLY_READ:
		lattice_ipc_set_string(object, "event_id", change->id);
		break;
	case LATTICE_TIMELINE_OP_RECEIPT:
		lattice_ipc_set_string(object, "event_id", change->id);
		lattice_ipc_set_string(object, "user_id", change->text);
		break;
	case LATTICE_TIMELINE_OP_THREAD:
		json_object_set_object_member(object, "thread", lattice_ipc_thread_to_json(LATTICE_THREAD(change->object)));
		break;
	case LATTICE_TIMELINE_OP_POLL:
		json_object_set_object_member(object, "poll", lattice_ipc_poll_to_json(LATTICE_POLL(change->object)));
		break;
	case LATTICE_TIMELINE_OP_GAME:
		json_object_set_object_member(object, "game",
			lattice_game_to_json_internal(LATTICE_GAME(change->object), (guint)change->state, change->text != NULL));
		break;
	case LATTICE_TIMELINE_OP_PREVIEW:
		lattice_ipc_set_string(object, "event_id", change->id);
		if (change->object != NULL)
		{
			LatticeUrlPreview *preview = LATTICE_URL_PREVIEW(change->object);
			JsonObject *p = json_object_new();

			lattice_ipc_set_string(p, "url", lattice_url_preview_get_url(preview));
			lattice_ipc_set_string(p, "title", lattice_url_preview_get_title(preview));
			lattice_ipc_set_string(p, "description", lattice_url_preview_get_description(preview));
			lattice_ipc_set_string(p, "site_name", lattice_url_preview_get_site_name(preview));
			lattice_ipc_set_string(p, "image_mxc", lattice_url_preview_get_image_mxc(preview));
			json_object_set_int_member(p, "image_width", lattice_url_preview_get_image_width(preview));
			json_object_set_int_member(p, "image_height", lattice_url_preview_get_image_height(preview));
			json_object_set_object_member(object, "preview", p);
		}
		break;
	case LATTICE_TIMELINE_OP_APPEND:
	case LATTICE_TIMELINE_OP_PREPEND:
	case LATTICE_TIMELINE_OP_ECHO:
	case LATTICE_TIMELINE_OP_REPLACE:
	case LATTICE_TIMELINE_OP_CLEAR:
	default:
		break;
	}
	return object;
}

/* The object with @id the client has, brought up to date, or a new one. */
static GObject *
keep_object(
	GHashTable  *table,
	const gchar *id,
	GObject     *fresh
){
	if (fresh != NULL && id != NULL && g_hash_table_lookup(table, id) != fresh)
		g_hash_table_replace(table, g_strdup(id), g_object_ref(fresh));
	return fresh;
}

gboolean
lattice_ipc_change_apply_json(
	JsonObject           *object,
	LatticeTimelineModel *timeline,
	const gchar          *room_id,
	GHashTable           *threads,
	GHashTable           *polls
){
	g_autoptr(LatticeEventData) data = NULL;
	g_autoptr(GObject) kept = NULL;
	LatticeTimelineChange change = { 0 };
	const gchar *name = lattice_ipc_get_string(object, "op");
	guint i;

	if (name == NULL)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(op_names) && strcmp(op_names[i], name) != 0; i++)
		;
	/* a newer daemon's change: this client does not know it */
	if (i == G_N_ELEMENTS(op_names))
		return FALSE;
	change.op = (LatticeTimelineOp)i;
	switch (change.op)
	{
	case LATTICE_TIMELINE_OP_APPEND:
	case LATTICE_TIMELINE_OP_PREPEND:
	case LATTICE_TIMELINE_OP_ECHO:
	case LATTICE_TIMELINE_OP_REPLACE:
		data = lattice_ipc_event_from_json(lattice_ipc_get_object(object, "event"));
		if (data == NULL)
			return FALSE;
		change.data = data;
		break;
	case LATTICE_TIMELINE_OP_SEND_STATE:
		change.id = lattice_ipc_get_string(object, "txn_id");
		change.state = lattice_ipc_get_enum(object, "state", LATTICE_TYPE_SEND_STATE, LATTICE_SEND_STATE_SENDING);
		break;
	case LATTICE_TIMELINE_OP_SEND_FAILED:
		change.id = lattice_ipc_get_string(object, "txn_id");
		change.text = lattice_ipc_get_string(object, "reason");
		break;
	case LATTICE_TIMELINE_OP_HELD:
		change.id = lattice_ipc_get_string(object, "txn_id");
		change.state = lattice_ipc_get_enum(object, "held", LATTICE_TYPE_HELD_STATE, LATTICE_HELD_STATE_NONE);
		break;
	case LATTICE_TIMELINE_OP_REMOVE_ECHO:
		change.id = lattice_ipc_get_string(object, "txn_id");
		break;
	case LATTICE_TIMELINE_OP_REMOVE:
	case LATTICE_TIMELINE_OP_FULLY_READ:
		change.id = lattice_ipc_get_string(object, "event_id");
		break;
	case LATTICE_TIMELINE_OP_RECEIPT:
		change.id = lattice_ipc_get_string(object, "event_id");
		change.text = lattice_ipc_get_string(object, "user_id");
		if (change.text == NULL)
			return FALSE;
		break;
	case LATTICE_TIMELINE_OP_THREAD:
	{
		JsonObject *t = lattice_ipc_get_object(object, "thread");
		const gchar *id = lattice_ipc_get_string(t, "root_id");

		if (id == NULL)
			return FALSE;
		kept = G_OBJECT(lattice_ipc_thread_from_json(t, room_id, g_hash_table_lookup(threads, id)));
		change.object = keep_object(threads, id, kept);
		break;
	}
	case LATTICE_TIMELINE_OP_POLL:
	{
		JsonObject *p = lattice_ipc_get_object(object, "poll");
		const gchar *id = lattice_ipc_get_string(p, "event_id");

		if (id == NULL)
			return FALSE;
		kept = G_OBJECT(lattice_ipc_poll_from_json(p, g_hash_table_lookup(polls, id)));
		change.object = keep_object(polls, id, kept);
		break;
	}
	case LATTICE_TIMELINE_OP_PREVIEW:
	{
		JsonObject *p = lattice_ipc_get_object(object, "preview");

		change.id = lattice_ipc_get_string(object, "event_id");
		if (p != NULL)
			kept = G_OBJECT(lattice_url_preview_new(lattice_ipc_get_string(p, "url"),
			                lattice_ipc_get_string(p, "title"), lattice_ipc_get_string(p, "description"),
			                lattice_ipc_get_string(p, "site_name"), lattice_ipc_get_string(p, "image_mxc"),
			                (gint)CLAMP(lattice_ipc_get_int(p, "image_width", 0), 0, 65535),
			                (gint)CLAMP(lattice_ipc_get_int(p, "image_height", 0), 0, 65535)));
		change.object = kept;
		break;
	}
	case LATTICE_TIMELINE_OP_CLEAR:
	default:
		break;
	}
	lattice_timeline_model_apply_change_internal(timeline, &change);
	return TRUE;
}
