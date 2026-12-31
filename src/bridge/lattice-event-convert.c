/* lattice-event-convert.c - MatrixEvent to LatticeEventData
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The one place that knows what a Matrix event looks like as a timeline
 * row (docs/bridge/index.org has the table):
 *
 *   m.room.message text/notice/emote  TEXT / NOTICE / EMOTE, body and the
 *                                     org.matrix.custom.html formatted
 *                                     body (the timeline model sanitizes)
 *   m.room.message image/file/...     IMAGE / FILE / AUDIO / VIDEO with
 *                                     the media info and BlurHash
 *   m.room.message m.location         LOCATION
 *   m.sticker                         STICKER
 *   (encrypted events carry matrix-glib's verdict: LatticeVerification
 *   and a plain-text detail for undecryptable ones; see
 *   lattice_convert_verification())
 *   m.room.encrypted                  the decrypted event (encrypted =
 *                                     TRUE) once matrix-glib attached it,
 *                                     else ENCRYPTED_UNDECRYPTABLE
 *   m.poll.start (and unstable)       POLL, the question as body
 *   org.lattice.game.start            GAME: the game and its players as
 *                                     body; the bridge attaches the live
 *                                     LatticeGame (lattice-bridge-games.c)
 *   org.lattice.game.action           not a row (the game folds it in);
 *                                     "[game move]" with
 *                                     ui.show_hidden_events
 *   m.call.member (and MSC3401)       CALL, "joined / left the call"
 *   org.matrix.msc4075.rtc.notification
 *                                     CALL, "started a (video) call"
 *   org.matrix.msc4310.rtc.decline    CALL, "declined the call"
 *   redacted events                   REDACTED
 *   state events                      STATE with a human summary: always
 *                                     for membership, name, topic, avatar,
 *                                     encryption, creation and upgrades;
 *                                     the rest only with
 *                                     ui.show_hidden_events
 *   anything else                     STATE "[type]" with
 *                                     ui.show_hidden_events, else nothing
 *
 * Edits, reactions and redactions are not rows: matrix-glib aggregates
 * them onto their targets and the bridge turns that into relations.
 *
 * Every string that came from the network (names, topics, bodies) is
 * untrusted: summaries are plain text, cut to a line and stripped of
 * control and bidi characters before they reach the model.
 */

#include "lattice.h"
#include "bridge/lattice-event-convert-private.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

/* the most published addresses of one event that are compared */
#define ADDRESSES_MAX (200)
#define NAME_MAX_CHARS  (64)
#define TOPIC_MAX_CHARS (160)

/*
 * lattice_convert_clean_line:
 *
 * The first line of untrusted @text as valid UTF-8 without control or
 * bidi override characters, cut to @max_chars (with an ellipsis).
 */
gchar *
lattice_convert_clean_line(
	const gchar *text,
	guint        max_chars
){
	g_autofree gchar *valid = NULL;
	g_autofree gchar *stripped = NULL;
	gchar *nl;
	glong n;

	if (text == NULL)
		return g_strdup("");
	valid = g_utf8_make_valid(text, -1);
	nl = strchr(valid, '\n');
	if (nl != NULL)
		*nl = '\0';
	stripped = lattice_rich_strip_controls(valid, -1);
	g_strstrip(stripped);
	n = g_utf8_strlen(stripped, -1);
	if (n > (glong)max_chars)
	{
		g_autofree gchar *cut = g_utf8_substring(stripped, 0, max_chars);

		return g_strconcat(cut, "\xe2\x80\xa6", NULL);
	}
	return g_steal_pointer(&stripped);
}

/*
 * lattice_convert_sender_name:
 *
 * The member's (disambiguated, already sanitised by matrix-glib) display
 * name, else the user id, as one clean line.
 */
gchar *
lattice_convert_sender_name(
	MatrixRoom  *room,
	const gchar *user_id
){
	MatrixRoomMember *member;
	const gchar *name;

	if (user_id == NULL)
		return g_strdup("Someone");
	member = (room != NULL) ? matrix_room_get_member(room, user_id) : NULL;
	name = (member != NULL) ? matrix_room_member_get_display_name(member) : NULL;
	return lattice_convert_clean_line((name != NULL && *name != '\0') ? name : user_id, NAME_MAX_CHARS);
}

/* The decrypted event when matrix-glib attached one, else @event itself. */
MatrixEvent *
lattice_convert_effective_event(
	MatrixEvent *event
){
	MatrixEvent *decrypted;

	if (MATRIX_IS_ENCRYPTED_EVENT(event))
	{
		decrypted = matrix_encrypted_event_get_decrypted(MATRIX_ENCRYPTED_EVENT(event));
		if (decrypted != NULL)
			return decrypted;
	}
	return event;
}

/* Whether @event is a message the user would call one (not state). */
gboolean
lattice_convert_is_message(
	MatrixEvent *event
){
	MatrixEvent *effective;

	if (matrix_event_is_state(event))
		return FALSE;
	effective = lattice_convert_effective_event(event);
	return MATRIX_IS_MESSAGE_EVENT(effective) || MATRIX_IS_ENCRYPTED_EVENT(effective) ||
	       MATRIX_IS_POLL_START_EVENT(effective);
}

static const gchar *
json_string(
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

/* ── state summaries ─────────────────────────────────────────────────── */

/* "Alice joined", "Alice invited Bob", ... for an m.room.member event. */
static gchar *
member_summary(
	MatrixRoom  *room,
	MatrixEvent *event,
	gboolean     show_hidden
){
	JsonObject *content;
	JsonObject *prev;
	const gchar *membership;
	const gchar *prev_membership;
	const gchar *target_id;
	const gchar *sender_id;
	const gchar *display;
	const gchar *prev_display;
	const gchar *reason;
	g_autofree gchar *sender = NULL;
	g_autofree gchar *target = NULL;
	g_autofree gchar *base = NULL;

	content = matrix_event_get_content(event);
	prev = MATRIX_IS_STATE_EVENT(event) ? matrix_state_event_get_prev_content(MATRIX_STATE_EVENT(event)) : NULL;
	membership = json_string(content, "membership");
	prev_membership = json_string(prev, "membership");
	target_id = matrix_event_get_state_key(event);
	sender_id = matrix_event_get_sender(event);
	display = json_string(content, "displayname");
	prev_display = json_string(prev, "displayname");
	reason = json_string(content, "reason");

	sender = lattice_convert_sender_name(room, sender_id);
	target = lattice_convert_clean_line((display != NULL && *display != '\0') ? display : target_id,
	                                    NAME_MAX_CHARS);
	if (membership == NULL)
		return NULL;

	if (g_strcmp0(membership, "join") == 0)
	{
		if (g_strcmp0(prev_membership, "join") == 0)
		{
			g_autofree gchar *old_name = NULL;

			/* a profile change of someone already in the room */
			if (g_strcmp0(display, prev_display) != 0)
			{
				old_name = lattice_convert_clean_line((prev_display != NULL && *prev_display != '\0')
				                                      ? prev_display : target_id, NAME_MAX_CHARS);
				if (display == NULL || *display == '\0')
					return g_strdup_printf("%s removed their display name", old_name);
				return g_strdup_printf("%s changed their display name to %s", old_name, target);
			}
			if (!show_hidden)
				return NULL;
			return g_strdup_printf("%s changed their avatar", target);
		}
		return g_strdup_printf("%s joined", target);
	}
	if (g_strcmp0(membership, "invite") == 0)
		base = g_strdup_printf("%s invited %s", sender, target);
	else if (g_strcmp0(membership, "ban") == 0)
		base = g_strdup_printf("%s banned %s", sender, target);
	else if (g_strcmp0(membership, "knock") == 0)
		base = g_strdup_printf("%s asked to join", target);
	else if (g_strcmp0(membership, "leave") == 0)
	{
		if (g_strcmp0(sender_id, target_id) == 0)
		{
			if (g_strcmp0(prev_membership, "invite") == 0)
				base = g_strdup_printf("%s declined the invitation", target);
			else if (g_strcmp0(prev_membership, "knock") == 0)
				base = g_strdup_printf("%s withdrew their request to join", target);
			else
				base = g_strdup_printf("%s left", target);
		}
		else if (g_strcmp0(prev_membership, "ban") == 0)
			base = g_strdup_printf("%s unbanned %s", sender, target);
		else if (g_strcmp0(prev_membership, "invite") == 0)
			base = g_strdup_printf("%s withdrew the invitation for %s", sender, target);
		else
			base = g_strdup_printf("%s removed %s", sender, target);
	}
	else
		return NULL;

	if (reason != NULL && *reason != '\0')
	{
		g_autofree gchar *why = lattice_convert_clean_line(reason, TOPIC_MAX_CHARS);

		return g_strdup_printf("%s: %s", base, why);
	}
	return g_steal_pointer(&base);
}

/*
 * lattice_convert_call_summary:
 *
 * The line for a MatrixRTC call notification (MSC4075: "Alice started a
 * video call") or decline (MSC4310: "Bob declined the call"), or NULL for
 * any other event.  The intent is read from the content; anything but
 * "video" counts as a voice call.
 */
gchar *
lattice_convert_call_summary(
	MatrixRoom  *room,
	MatrixEvent *event
){
	const gchar *type;
	JsonObject *content;
	g_autofree gchar *sender = NULL;

	type = matrix_event_get_event_type(event);
	if (g_strcmp0(type, LATTICE_CALL_NOTIFICATION_TYPE) != 0 && g_strcmp0(type, LATTICE_CALL_DECLINE_TYPE) != 0)
		return NULL;
	content = matrix_event_get_content(event);
	sender = lattice_convert_sender_name(room, matrix_event_get_sender(event));
	if (g_strcmp0(type, LATTICE_CALL_DECLINE_TYPE) == 0)
		return g_strdup_printf("%s declined the call", sender);
	return g_strdup_printf("%s started a %scall", sender,
	                       g_strcmp0(json_string(content, "m.call.intent"), "video") == 0 ? "video " : "");
}

/* The addresses @content publishes beside the main one: strings only. */
static GPtrArray *
other_addresses(
	JsonObject *content
){
	GPtrArray *found = g_ptr_array_new();
	JsonNode *node = content != NULL ? json_object_get_member(content, "alt_aliases") : NULL;
	JsonArray *list = node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
	guint i;

	for (i = 0; list != NULL && i < json_array_get_length(list) && i < ADDRESSES_MAX; i++)
	{
		JsonNode *one = json_array_get_element(list, i);

		if (JSON_NODE_HOLDS_VALUE(one) && json_node_get_value_type(one) == G_TYPE_STRING)
			g_ptr_array_add(found, (gpointer)json_node_get_string(one));
	}
	return found;
}

/* The first address @content publishes beside the main one that @other
 * does not publish at all, or NULL. */
static const gchar *
address_only_in(
	JsonObject *content,
	JsonObject *other
){
	g_autoptr(GPtrArray) mine = other_addresses(content);
	g_autoptr(GPtrArray) theirs = other_addresses(other);
	guint i;

	for (i = 0; i < mine->len; i++)
	{
		const gchar *one = g_ptr_array_index(mine, i);

		if (g_strcmp0(one, json_string(other, "alias")) != 0 &&
		    !g_ptr_array_find_with_equal_func(theirs, one, g_str_equal, NULL))
			return one;
	}
	return NULL;
}

/* m.room.canonical_alias: the main address when it changed, else the first
 * of the others that came or went. */
static gchar *
address_summary(
	MatrixEvent *event,
	JsonObject  *content,
	const gchar *sender
){
	JsonObject *prev = MATRIX_IS_STATE_EVENT(event) ? matrix_state_event_get_prev_content(MATRIX_STATE_EVENT(event)) : NULL;
	const gchar *alias = json_string(content, "alias");
	const gchar *before = json_string(prev, "alias");
	const gchar *added = address_only_in(content, prev);
	const gchar *removed = address_only_in(prev, content);
	g_autofree gchar *clean = NULL;

	if (alias != NULL && *alias == '\0')
		alias = NULL;
	if (before != NULL && *before == '\0')
		before = NULL;
	if (g_strcmp0(alias, before) != 0)
	{
		if (alias == NULL)
			return g_strdup_printf("%s removed the main address", sender);
		clean = lattice_convert_clean_line(alias, NAME_MAX_CHARS * 4);
		return g_strdup_printf("%s set the main address to %s", sender, clean);
	}
	if (added != NULL || removed != NULL)
	{
		clean = lattice_convert_clean_line(added != NULL ? added : removed, NAME_MAX_CHARS * 4);
		return g_strdup_printf(added != NULL ? "%s added the address %s" : "%s removed the address %s", sender, clean);
	}
	return g_strdup_printf("%s changed the room's addresses", sender);
}

/*
 * lattice_convert_state_summary:
 *
 * One line of plain text for a state event, or NULL when the event is
 * hidden (not important and @show_hidden off).
 */
gchar *
lattice_convert_state_summary(
	MatrixRoom  *room,
	MatrixEvent *event,
	gboolean     show_hidden
){
	const gchar *type;
	JsonObject *content;
	g_autofree gchar *sender = NULL;

	type = matrix_event_get_event_type(event);
	content = matrix_event_get_content(event);
	if (g_strcmp0(type, "m.room.member") == 0)
		return member_summary(room, event, show_hidden);

	sender = lattice_convert_sender_name(room, matrix_event_get_sender(event));
	if (MATRIX_IS_CALL_MEMBER_EVENT(event))
	{
		if (matrix_call_member_event_is_active(MATRIX_CALL_MEMBER_EVENT(event)))
			return g_strdup_printf("%s joined the call", sender);
		return g_strdup_printf("%s left the call", sender);
	}
	if (g_strcmp0(type, "m.room.name") == 0)
	{
		const gchar *name = json_string(content, "name");
		g_autofree gchar *clean = NULL;

		if (name == NULL || *name == '\0')
			return g_strdup_printf("%s removed the room name", sender);
		clean = lattice_convert_clean_line(name, NAME_MAX_CHARS);
		return g_strdup_printf("%s changed the room name to %s", sender, clean);
	}
	if (g_strcmp0(type, "m.room.topic") == 0)
	{
		const gchar *topic = json_string(content, "topic");
		g_autofree gchar *clean = NULL;

		if (topic == NULL || *topic == '\0')
			return g_strdup_printf("%s removed the topic", sender);
		clean = lattice_convert_clean_line(topic, TOPIC_MAX_CHARS);
		return g_strdup_printf("%s changed the topic to %s", sender, clean);
	}
	if (g_strcmp0(type, "m.room.avatar") == 0)
		return g_strdup_printf("%s changed the room avatar", sender);
	if (g_strcmp0(type, "m.room.canonical_alias") == 0)
		return address_summary(event, content, sender);
	if (g_strcmp0(type, "m.room.encryption") == 0)
		return g_strdup_printf("%s turned on end-to-end encryption", sender);
	if (g_strcmp0(type, "m.room.create") == 0)
		return g_strdup_printf("%s created the room", sender);
	if (g_strcmp0(type, "m.room.tombstone") == 0)
		return g_strdup_printf("%s upgraded this room", sender);

	if (!show_hidden)
		return NULL;
	if (g_strcmp0(type, "m.room.join_rules") == 0)
		return g_strdup_printf("%s changed who can join", sender);
	if (g_strcmp0(type, "m.room.history_visibility") == 0)
		return g_strdup_printf("%s changed who can read the history", sender);
	if (g_strcmp0(type, "m.room.guest_access") == 0)
		return g_strdup_printf("%s changed guest access", sender);
	if (g_strcmp0(type, "m.room.power_levels") == 0)
		return g_strdup_printf("%s changed the power levels", sender);
	if (g_strcmp0(type, "m.room.pinned_events") == 0)
		return g_strdup_printf("%s changed the pinned messages", sender);
	{
		g_autofree gchar *clean = lattice_convert_clean_line(type, NAME_MAX_CHARS * 2);

		return g_strdup_printf("%s sent [%s]", sender, clean);
	}
}

/* ── messages ────────────────────────────────────────────────────────── */

static LatticeTimelineItemKind
kind_for_msgtype(
	MatrixMessageEvent *message
){
	if (matrix_message_event_is_sticker(message))
		return LATTICE_TIMELINE_ITEM_KIND_STICKER;
	switch (matrix_message_event_get_msg_type(message))
	{
	case MATRIX_MSG_TYPE_NOTICE:
		return LATTICE_TIMELINE_ITEM_KIND_NOTICE;
	case MATRIX_MSG_TYPE_EMOTE:
		return LATTICE_TIMELINE_ITEM_KIND_EMOTE;
	case MATRIX_MSG_TYPE_IMAGE:
		return LATTICE_TIMELINE_ITEM_KIND_IMAGE;
	case MATRIX_MSG_TYPE_FILE:
		return LATTICE_TIMELINE_ITEM_KIND_FILE;
	case MATRIX_MSG_TYPE_AUDIO:
		return LATTICE_TIMELINE_ITEM_KIND_AUDIO;
	case MATRIX_MSG_TYPE_VIDEO:
		return LATTICE_TIMELINE_ITEM_KIND_VIDEO;
	case MATRIX_MSG_TYPE_LOCATION:
		return LATTICE_TIMELINE_ITEM_KIND_LOCATION;
	case MATRIX_MSG_TYPE_STICKER:
		return LATTICE_TIMELINE_ITEM_KIND_STICKER;
	case MATRIX_MSG_TYPE_TEXT:
	case MATRIX_MSG_TYPE_UNKNOWN:
	default:
		return LATTICE_TIMELINE_ITEM_KIND_TEXT;
	}
}

gchar *
lattice_convert_media_uri(
	const gchar *address
){
	/* '#' is in no valid mxc:// URI */
	return address != NULL ? g_strndup(address, strcspn(address, "#")) : NULL;
}

gchar *
lattice_convert_media_address(
	MatrixMediaInfo *info
){
	const gchar *url = matrix_media_info_get_url(info);
	JsonObject *file = matrix_media_info_is_encrypted(info) ? matrix_media_info_get_encrypted_file(info) : NULL;
	g_autoptr(JsonNode) node = NULL;
	g_autofree gchar *digest = NULL;
	gchar *json;

	if (url == NULL || file == NULL)
		return g_strdup(url);
	/* the whole file object: key, iv and hash */
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, file);
	json = json_to_string(node, FALSE);
	digest = g_compute_checksum_for_string(G_CHECKSUM_SHA256, json, -1);
	matrix_secure_free_string(json);
	return g_strdup_printf("%s#k=%.32s", url, digest);
}

/* Fills body, formatted body, reply and media from an m.room.message. */
static void
fill_message(
	LatticeEventData   *data,
	MatrixMessageEvent *message
){
	const gchar *formatted;
	g_autoptr(MatrixMediaInfo) info = NULL;

	formatted = NULL;
	if (g_strcmp0(matrix_message_event_get_format(message), LATTICE_MARKDOWN_FORMAT) == 0)
		formatted = matrix_message_event_get_formatted_body(message);
	lattice_event_data_set_body(data, matrix_message_event_get_body(message), formatted);
	lattice_event_data_set_reply(data, matrix_message_event_get_in_reply_to(message),
	                             matrix_message_event_get_thread_root(message));
	info = matrix_message_event_get_media_info(message);
	if (info != NULL)
	{
		g_autofree gchar *address = lattice_convert_media_address(info);
		gint64 size;

		size = matrix_media_info_get_size(info);
		lattice_event_data_set_media(data, address, matrix_media_info_get_mimetype(info),
		                             size > 0 ? (guint64)size : 0,
		                             (guint)MAX(matrix_media_info_get_width(info), 0),
		                             (guint)MAX(matrix_media_info_get_height(info), 0),
		                             matrix_media_info_get_blurhash(info));
		/* with a filename that differs from it, the body is a caption */
		lattice_event_data_set_media_filename(data, matrix_media_info_get_filename(info));
	}
	/* voice messages (MSC3245): matrix-glib validated and bounded the waveform */
	if (matrix_message_event_is_voice(message))
	{
		g_autofree guint16 *waveform = NULL;
		gsize n = 0;

		waveform = matrix_message_event_get_audio_waveform(message, &n);
		lattice_event_data_set_voice(data, matrix_message_event_get_audio_duration(message), waveform,
		                             (guint)MIN(n, (gsize)LATTICE_VOICE_WAVEFORM_MAX));
	}
	/* any other audio file: its length, when the sender gave it (info.duration) */
	else if (matrix_message_event_get_audio_duration(message) > 0)
		data->audio_duration_ms = matrix_message_event_get_audio_duration(message);
}

/* The common part of every row: ids, sender and its profile, time. */
static LatticeEventData *
new_data(
	MatrixRoom              *room,
	MatrixEvent             *event,
	LatticeTimelineItemKind  kind
){
	LatticeEventData *data;
	MatrixRoomMember *member;
	const gchar *sender;
	g_autofree gchar *name = NULL;

	sender = matrix_event_get_sender(event);
	data = lattice_event_data_new(matrix_event_get_event_id(event), sender,
	                              matrix_event_get_origin_server_ts(event), kind);
	member = (sender != NULL) ? matrix_room_get_member(room, sender) : NULL;
	name = lattice_convert_sender_name(room, sender);
	lattice_event_data_set_sender_profile(data, name,
	                                      member != NULL ? matrix_room_member_get_avatar_url(member) : NULL);
	return data;
}

/*
 * lattice_convert_verification:
 *
 * matrix-glib's verdict on an encrypted event as a badge and a reason the
 * user reads.  Plain events get no badge.
 */
void
lattice_convert_verification(
	MatrixEvent      *event,
	LatticeEventData *data
){
	MatrixEncryptedEvent *encrypted;
	const GError *failure;
	LatticeVerification verification;
	const gchar *detail;

	if (!MATRIX_IS_ENCRYPTED_EVENT(event))
	{
		lattice_event_data_set_encryption(data, FALSE, LATTICE_VERIFICATION_NONE);
		return;
	}
	encrypted = MATRIX_ENCRYPTED_EVENT(event);
	detail = NULL;
	switch (matrix_encrypted_event_get_verification(encrypted))
	{
	case MATRIX_EVENT_VERIFICATION_VERIFIED:
		verification = LATTICE_VERIFICATION_VERIFIED;
		break;
	case MATRIX_EVENT_VERIFICATION_UNVERIFIED_DEVICE:
		verification = LATTICE_VERIFICATION_UNVERIFIED;
		break;
	case MATRIX_EVENT_VERIFICATION_UNKNOWN_DEVICE:
		verification = LATTICE_VERIFICATION_UNKNOWN_DEVICE;
		break;
	case MATRIX_EVENT_VERIFICATION_UNTRUSTED_FORWARDED:
		verification = LATTICE_VERIFICATION_UNTRUSTED_FORWARDED;
		break;
	case MATRIX_EVENT_VERIFICATION_UNDECRYPTABLE:
		verification = LATTICE_VERIFICATION_UNDECRYPTABLE;
		failure = matrix_encrypted_event_get_decryption_error(encrypted);
		if (failure != NULL && failure->domain == MATRIX_ERROR)
		{
			switch (failure->code)
			{
			case MATRIX_ERROR_KEY:
				detail = "The key has not arrived yet; it may come from another of your sessions or the backup";
				break;
			case MATRIX_ERROR_UNTRUSTED:
				detail = "The sender did not share the key with this session (it may not be verified)";
				break;
			case MATRIX_ERROR_UNKNOWN_MESSAGE_INDEX:
				detail = "This session received the key after the message was sent";
				break;
			case MATRIX_ERROR_REPLAY:
				detail = "Refused: this message was replayed";
				break;
			case MATRIX_ERROR_NOT_SUPPORTED:
				detail = "Encrypted with a method lattice does not support";
				break;
			default:
				detail = "The message is damaged or was not meant for this session";
				break;
			}
		}
		else
			detail = "The message could not be decrypted";
		break;
	case MATRIX_EVENT_VERIFICATION_PENDING:
	default:
		verification = matrix_encrypted_event_get_decrypted(encrypted) != NULL ? LATTICE_VERIFICATION_UNVERIFIED
		                                                                        : LATTICE_VERIFICATION_UNDECRYPTABLE;
		if (verification == LATTICE_VERIFICATION_UNDECRYPTABLE)
			detail = "Waiting for the key to decrypt this message";
		break;
	}
	lattice_event_data_set_encryption(data, TRUE, verification);
	lattice_event_data_set_verification_detail(data, detail);
}

/*
 * lattice_convert_may_be_cleartext:
 *
 * Whether @event is a message of the room (text, media, sticker, poll,
 * game) that came in clear text although the room is encrypted now.  It
 * may still be from before the encryption: that is the caller's to say
 * (sent_before_encryption(), or its place in the timeline).  Our own
 * echo is no such event: what was sent is its encrypted copy.  Reactions,
 * redactions, state and call signalling are sent in clear text by many
 * clients and by the specification, and are not messages.
 */
gboolean
lattice_convert_may_be_cleartext(
	MatrixRoom  *room,
	MatrixEvent *event
){
	if (!matrix_room_is_encrypted(room) || MATRIX_IS_ENCRYPTED_EVENT(event) || matrix_event_is_state(event) ||
	    matrix_event_is_local_echo(event) || matrix_event_is_redacted(event))
		return FALSE;
	return MATRIX_IS_MESSAGE_EVENT(event) || MATRIX_IS_POLL_START_EVENT(event) ||
	       g_strcmp0(matrix_event_get_event_type(event), LATTICE_GAME_EVENT_START) == 0;
}

/* The mark, and the sentence that goes with it. */
void
lattice_convert_warn_cleartext(
	LatticeEventData *data
){
	lattice_event_data_set_cleartext_warning(data, TRUE);
	lattice_event_data_set_verification_detail(data, "Not encrypted, although this room is: the homeserver could "
	                                                 "read this message, and could have written it");
}

/*
 * Whether @event says it is older than the room's encryption.  Its time
 * is what the homeserver says; the bridge, which knows the event's place
 * in the timeline, marks what comes after encrypted messages whatever
 * time it claims (feed_event()).
 */
static gboolean
sent_before_encryption(
	MatrixRoom  *room,
	MatrixEvent *event
){
	MatrixEvent *enabled = matrix_room_get_state_event(room, "m.room.encryption", "");

	return enabled != NULL && matrix_event_get_origin_server_ts(event) < matrix_event_get_origin_server_ts(enabled);
}

/* The row's encryption: the verdict on @event, or that it has none. */
static void
convert_encryption(
	MatrixRoom       *room,
	MatrixEvent      *event,
	LatticeEventData *data
){
	lattice_convert_verification(event, data);
	if (lattice_convert_may_be_cleartext(room, event) && !sent_before_encryption(room, event))
		lattice_convert_warn_cleartext(data);
}

/*
 * lattice_convert_game_title:
 *
 * A game start's line: "Chess: Alice vs Bob", "Blackjack: Alice, Bob",
 * or, for a game this build cannot read, what the sender tried.  The
 * names are room members' (cleaned), never the content's strings.
 */
gchar *
lattice_convert_game_title(
	MatrixRoom  *room,
	MatrixEvent *effective
){
	JsonObject *content;
	JsonNode *node;
	JsonArray *players;
	LatticeGameKind kind;
	GString *out;
	const gchar *game;
	guint n;
	guint i;

	content = matrix_event_get_content(effective);
	game = NULL;
	if (content != NULL && json_object_has_member(content, "game"))
	{
		node = json_object_get_member(content, "game");
		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			game = json_node_get_string(node);
	}
	if (!lattice_game_kind_from_string(game, &kind))
		return g_strdup("Started a game this version of lattice cannot play");

	out = g_string_new(lattice_game_kind_get_title(kind));
	players = NULL;
	if (json_object_has_member(content, "players"))
	{
		node = json_object_get_member(content, "players");
		if (JSON_NODE_HOLDS_ARRAY(node))
			players = json_node_get_array(node);
	}
	n = players != NULL ? MIN(json_array_get_length(players), LATTICE_GAME_MAX_PLAYERS) : 0;
	for (i = 0; i < n; i++)
	{
		JsonNode *p;
		g_autofree gchar *name = NULL;

		p = json_array_get_element(players, i);
		if (!JSON_NODE_HOLDS_VALUE(p) || json_node_get_value_type(p) != G_TYPE_STRING)
			continue;
		name = lattice_convert_sender_name(room, json_node_get_string(p));
		g_string_append(out, i == 0 ? ": " : (n == 2 ? " vs " : ", "));
		g_string_append(out, name);
	}
	return g_string_free(out, FALSE);
}

/*
 * lattice_convert_event:
 *
 * The row for @event, or NULL when it is not shown (a hidden state
 * event, an unknown type without ui.show_hidden_events, a poll response).
 * The transaction id is left unset: the bridge maps local echoes itself.
 */
LatticeEventData *
lattice_convert_event(
	MatrixRoom  *room,
	MatrixEvent *event,
	gboolean     show_hidden
){
	LatticeEventData *data;
	MatrixEvent *effective;
	gboolean encrypted;
	g_autofree gchar *summary = NULL;

	g_return_val_if_fail(MATRIX_IS_EVENT(event), NULL);

	encrypted = MATRIX_IS_ENCRYPTED_EVENT(event);
	effective = lattice_convert_effective_event(event);

	/* deleted: a tombstone row whatever it was */
	if (matrix_event_is_redacted(event) && !matrix_event_is_state(event))
	{
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_REDACTED);
		lattice_event_data_set_encryption(data, encrypted, LATTICE_VERIFICATION_NONE);
		return data;
	}

	if (matrix_event_is_state(event))
	{
		summary = lattice_convert_state_summary(room, event, show_hidden);
		if (summary == NULL)
			return NULL;
		data = new_data(room, event, MATRIX_IS_CALL_MEMBER_EVENT(event)
		                ? LATTICE_TIMELINE_ITEM_KIND_CALL : LATTICE_TIMELINE_ITEM_KIND_STATE);
		lattice_event_data_set_body(data, summary, NULL);
		return data;
	}

	/* an in-room verification request is a message (msgtype
	 * m.key.verification.request) whose body is a fallback for clients
	 * without verification ("...your client does not support in-chat key
	 * verification"); lattice supports it, so the row says what happened
	 * and the frontends' verification prompt does the rest */
	if (MATRIX_IS_MESSAGE_EVENT(effective) &&
	    g_strcmp0(matrix_message_event_get_msgtype_string(MATRIX_MESSAGE_EVENT(effective)),
	              "m.key.verification.request") == 0)
	{
		g_autofree gchar *who = lattice_convert_sender_name(room, matrix_event_get_sender(event));
		JsonObject *content = matrix_event_get_content(effective);
		JsonNode *to_node = (content != NULL) ? json_object_get_member(content, "to") : NULL;
		/* untrusted content: a string or nothing */
		const gchar *to = (to_node != NULL && JSON_NODE_HOLDS_VALUE(to_node) &&
		                   json_node_get_value_type(to_node) == G_TYPE_STRING)
		                  ? json_node_get_string(to_node) : NULL;
		g_autofree gchar *whom = (to != NULL) ? lattice_convert_sender_name(room, to) : NULL;
		g_autofree gchar *line = NULL;

		line = (whom != NULL) ? g_strdup_printf("%s asked %s to verify them", who, whom)
		                      : g_strdup_printf("%s asked to verify", who);
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_STATE);
		lattice_event_data_set_body(data, line, NULL);
		return data;
	}

	if (MATRIX_IS_MESSAGE_EVENT(effective))
	{
		data = new_data(room, event, kind_for_msgtype(MATRIX_MESSAGE_EVENT(effective)));
		fill_message(data, MATRIX_MESSAGE_EVENT(effective));
		/* MSC3488 location blocks, else geo_uri (matrix-glib validates) */
		if (data->kind == LATTICE_TIMELINE_ITEM_KIND_LOCATION)
			lattice_event_data_set_geo_uri(data, matrix_event_get_location_uri(effective));
		convert_encryption(room, event, data);
		return data;
	}

	if (MATRIX_IS_ENCRYPTED_EVENT(effective))
	{
		/* not decrypted (yet): the row is re-rendered when the key arrives */
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE);
		convert_encryption(room, event, data);
		if (data->verification != LATTICE_VERIFICATION_UNDECRYPTABLE)
		{
			lattice_event_data_set_encryption(data, TRUE, LATTICE_VERIFICATION_UNDECRYPTABLE);
			lattice_event_data_set_verification_detail(data, "Waiting for the key to decrypt this message");
		}
		lattice_event_data_set_body(data, "Unable to decrypt this message", NULL);
		return data;
	}

	if (MATRIX_IS_POLL_START_EVENT(effective))
	{
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_POLL);
		lattice_event_data_set_body(data, matrix_poll_start_event_get_question(MATRIX_POLL_START_EVENT(effective)),
		                            NULL);
		convert_encryption(room, event, data);
		return data;
	}

	if (MATRIX_IS_POLL_RESPONSE_EVENT(effective) || MATRIX_IS_POLL_END_EVENT(effective))
	{
		if (!show_hidden)
			return NULL;
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_STATE);
		lattice_event_data_set_body(data, MATRIX_IS_POLL_END_EVENT(effective) ? "Poll ended" : "Voted in a poll",
		                            NULL);
		return data;
	}

	if (g_strcmp0(matrix_event_get_event_type(effective), LATTICE_GAME_EVENT_START) == 0)
	{
		summary = lattice_convert_game_title(room, effective);
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_GAME);
		lattice_event_data_set_body(data, summary, NULL);
		convert_encryption(room, event, data);
		return data;
	}
	if (g_strcmp0(matrix_event_get_event_type(effective), LATTICE_GAME_EVENT_ACTION) == 0)
	{
		if (!show_hidden)
			return NULL;
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_STATE);
		lattice_event_data_set_body(data, "[game move]", NULL);
		return data;
	}

	/* MatrixRTC ringing and declines: who started the call, who said no */
	summary = lattice_convert_call_summary(room, effective);
	if (summary != NULL)
	{
		data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_CALL);
		lattice_event_data_set_body(data, summary, NULL);
		convert_encryption(room, event, data);
		return data;
	}

	/* an event type lattice does not draw */
	if (!show_hidden)
		return NULL;
	{
		g_autofree gchar *type = lattice_convert_clean_line(matrix_event_get_event_type(effective), 128);

		summary = g_strdup_printf("[%s]", type);
	}
	data = new_data(room, event, LATTICE_TIMELINE_ITEM_KIND_STATE);
	lattice_event_data_set_body(data, summary, NULL);
	return data;
}

/*
 * lattice_convert_edit:
 *
 * When @event was edited, the edit as a REPLACE relation (the newest
 * valid replacement matrix-glib chose, its body already effective in
 * @event), so the row is marked "(edited)".  NULL otherwise.
 */
LatticeEventData *
lattice_convert_edit(
	MatrixRoom  *room,
	MatrixEvent *event
){
	MatrixEvent *effective;
	MatrixEvent *replacement;
	LatticeEventData *data;
	const gchar *formatted;
	MatrixMessageEvent *message;

	effective = lattice_convert_effective_event(event);
	if (matrix_event_is_redacted(event) || !MATRIX_IS_MESSAGE_EVENT(effective) ||
	    !matrix_event_is_edited(effective))
		return NULL;
	replacement = matrix_event_get_replacement(effective);
	if (replacement == NULL || matrix_event_get_event_id(event) == NULL)
		return NULL;
	message = MATRIX_MESSAGE_EVENT(effective);
	/* the edit's own sender and its own encryption: the model checks the
	 * sender, and the row's trust badge is the weaker of the original's
	 * and the edit's (an unverified or plaintext edit must not wear the
	 * original's "verified") */
	data = lattice_event_data_new(matrix_event_get_event_id(replacement), matrix_event_get_sender(replacement),
	                              matrix_event_get_origin_server_ts(replacement), kind_for_msgtype(message));
	{
		/* the edit as it arrived: its encrypted envelope carries the
		 * verification (the replacement itself is the decrypted content) */
		MatrixEvent *envelope = matrix_event_get_replacement_envelope(effective);

		lattice_convert_verification(envelope != NULL ? envelope : replacement, data);
	}
	formatted = NULL;
	if (g_strcmp0(matrix_message_event_get_format(message), LATTICE_MARKDOWN_FORMAT) == 0)
		formatted = matrix_message_event_get_formatted_body(message);
	lattice_event_data_set_body(data, matrix_message_event_get_body(message), formatted);
	lattice_event_data_set_relation(data, LATTICE_EVENT_RELATION_REPLACE, matrix_event_get_event_id(event), NULL);
	(void)room;
	return data;
}

/*
 * lattice_convert_preview:
 *
 * The room list's last-message line: "You: ...", "Alice: ...",
 * "* Alice waves", "Alice sent an image", "Encrypted message", or a
 * state summary.  NULL for events that make no preview.
 */
gchar *
lattice_convert_preview(
	MatrixRoom  *room,
	MatrixEvent *event,
	const gchar *own_user_id
){
	MatrixEvent *effective;
	const gchar *sender_id;
	g_autofree gchar *who = NULL;
	g_autofree gchar *line = NULL;
	const gchar *what;

	sender_id = matrix_event_get_sender(event);
	who = (own_user_id != NULL && g_strcmp0(sender_id, own_user_id) == 0)
	      ? g_strdup("You") : lattice_convert_sender_name(room, sender_id);
	if (matrix_event_is_state(event))
		return lattice_convert_state_summary(room, event, FALSE);
	if (matrix_event_is_redacted(event))
		return g_strdup_printf("%s deleted a message", who);
	effective = lattice_convert_effective_event(event);
	if (MATRIX_IS_ENCRYPTED_EVENT(effective))
		return g_strdup_printf("%s: Encrypted message", who);
	if (MATRIX_IS_POLL_START_EVENT(effective))
	{
		line = lattice_convert_clean_line(matrix_poll_start_event_get_question(MATRIX_POLL_START_EVENT(effective)),
		                                  LATTICE_CONVERT_PREVIEW_MAX);
		return g_strdup_printf("%s: Poll: %s", who, line);
	}
	if (g_strcmp0(matrix_event_get_event_type(effective), LATTICE_GAME_EVENT_START) == 0)
	{
		line = lattice_convert_game_title(room, effective);
		return g_strdup_printf("%s started a game: %s", who, line);
	}
	if (!MATRIX_IS_MESSAGE_EVENT(effective))
		return lattice_convert_call_summary(room, effective);

	what = NULL;
	switch (kind_for_msgtype(MATRIX_MESSAGE_EVENT(effective)))
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
		what = "sent an image";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
		what = "sent a file";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
		what = matrix_message_event_is_voice(MATRIX_MESSAGE_EVENT(effective)) ? "sent a voice message"
		                                                                    : "sent an audio file";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		what = "sent a video";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_STICKER:
		what = "sent a sticker";
		break;
	case LATTICE_TIMELINE_ITEM_KIND_LOCATION:
		what = "shared a location";
		break;
	default:
		break;
	}
	if (what != NULL)
	{
		const gchar *caption = matrix_message_event_get_caption(MATRIX_MESSAGE_EVENT(effective));

		/* a captioned attachment: what it is, then what was said with it */
		if (caption != NULL)
		{
			line = lattice_convert_clean_line(caption, LATTICE_CONVERT_PREVIEW_MAX);
			return g_strdup_printf("%s %s: %s", who, what, line);
		}
		return g_strdup_printf("%s %s", who, what);
	}
	line = lattice_convert_clean_line(matrix_message_event_get_body(MATRIX_MESSAGE_EVENT(effective)),
	                                  LATTICE_CONVERT_PREVIEW_MAX);
	if (matrix_message_event_get_msg_type(MATRIX_MESSAGE_EVENT(effective)) == MATRIX_MSG_TYPE_EMOTE)
		return g_strdup_printf("* %s %s", who, line);
	return g_strdup_printf("%s: %s", who, line);
}

/* ── the name of a reaction's custom emoji ───────────────────────────── */

/* MSC4027: the name beside the picture, and as clients send it until then */
#define REACTION_NAME          "shortcode"
#define REACTION_NAME_UNSTABLE "com.beeper.reaction.shortcode"

/*
 * lattice_convert_reaction_name:
 * @data: the annotation made of it
 * @timeline: the room's timeline
 * @reaction_id: the reaction event
 *
 * What the sender calls the custom emoji they reacted with, when they say
 * so: a stranger's word, checked by lattice_event_data_set_reaction_shortcode().
 */
void
lattice_convert_reaction_name(
	LatticeEventData *data,
	MatrixTimeline   *timeline,
	const gchar      *reaction_id
){
	static const gchar *const members[] = { REACTION_NAME, REACTION_NAME_UNSTABLE };
	MatrixEvent *event = matrix_timeline_lookup_event(timeline, reaction_id);
	JsonObject *content;
	guint i;

	if (event == NULL || !lattice_sticker_validate_mxc_uri(data->reaction_key, NULL))
		return;
	content = matrix_event_get_content(lattice_convert_effective_event(event));
	for (i = 0; content != NULL && i < G_N_ELEMENTS(members) && data->reaction_shortcode == NULL; i++)
	{
		JsonNode *node = json_object_get_member(content, members[i]);

		if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			lattice_event_data_set_reaction_shortcode(data, json_node_get_string(node));
	}
}

/*
 * lattice_convert_send_reaction:
 *
 * Queues the reaction @data, with the name of a custom emoji beside it.
 *
 * Returns: (transfer full) (nullable): the local echo
 */
MatrixEvent *
lattice_convert_send_reaction(
	MatrixRoom             *room,
	const LatticeEventData *data,
	GError                **error
){
	g_autoptr(JsonObject) content = NULL;
	g_autofree gchar *name = NULL;
	JsonObject *relates_to;

	/* a target that is still being sent is refused there */
	if (data->reaction_shortcode == NULL || data->relates_to == NULL || data->relates_to[0] != '$' ||
	    g_str_has_prefix(data->relates_to, "$local."))
		return matrix_room_send_reaction(room, data->relates_to, data->reaction_key, error);
	name = g_strdup_printf(":%s:", data->reaction_shortcode);
	content = json_object_new();
	relates_to = json_object_new();
	json_object_set_string_member(relates_to, "rel_type", "m.annotation");
	json_object_set_string_member(relates_to, "event_id", data->relates_to);
	json_object_set_string_member(relates_to, "key", data->reaction_key);
	json_object_set_object_member(content, "m.relates_to", relates_to);
	json_object_set_string_member(content, REACTION_NAME, name);
	json_object_set_string_member(content, REACTION_NAME_UNSTABLE, name);
	return matrix_room_send_event(room, "m.reaction", content, error);
}
