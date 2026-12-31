/* lattice-event-data.c - plain input for the timeline model
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include "lattice.h"

/* ── enums ───────────────────────────────────────────────────────────── */

static const GEnumValue kind_values[] = {
	{ LATTICE_TIMELINE_ITEM_KIND_TEXT, "LATTICE_TIMELINE_ITEM_KIND_TEXT", "text" },
	{ LATTICE_TIMELINE_ITEM_KIND_NOTICE, "LATTICE_TIMELINE_ITEM_KIND_NOTICE", "notice" },
	{ LATTICE_TIMELINE_ITEM_KIND_EMOTE, "LATTICE_TIMELINE_ITEM_KIND_EMOTE", "emote" },
	{ LATTICE_TIMELINE_ITEM_KIND_IMAGE, "LATTICE_TIMELINE_ITEM_KIND_IMAGE", "image" },
	{ LATTICE_TIMELINE_ITEM_KIND_FILE, "LATTICE_TIMELINE_ITEM_KIND_FILE", "file" },
	{ LATTICE_TIMELINE_ITEM_KIND_AUDIO, "LATTICE_TIMELINE_ITEM_KIND_AUDIO", "audio" },
	{ LATTICE_TIMELINE_ITEM_KIND_VIDEO, "LATTICE_TIMELINE_ITEM_KIND_VIDEO", "video" },
	{ LATTICE_TIMELINE_ITEM_KIND_STICKER, "LATTICE_TIMELINE_ITEM_KIND_STICKER", "sticker" },
	{ LATTICE_TIMELINE_ITEM_KIND_STATE, "LATTICE_TIMELINE_ITEM_KIND_STATE", "state" },
	{ LATTICE_TIMELINE_ITEM_KIND_REDACTED, "LATTICE_TIMELINE_ITEM_KIND_REDACTED", "redacted" },
	{ LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE, "LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE",
	  "encrypted-undecryptable" },
	{ LATTICE_TIMELINE_ITEM_KIND_CALL, "LATTICE_TIMELINE_ITEM_KIND_CALL", "call" },
	{ LATTICE_TIMELINE_ITEM_KIND_POLL, "LATTICE_TIMELINE_ITEM_KIND_POLL", "poll" },
	{ LATTICE_TIMELINE_ITEM_KIND_LOCATION, "LATTICE_TIMELINE_ITEM_KIND_LOCATION", "location" },
	{ LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER, "LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER", "day-divider" },
	{ LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER, "LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER", "unread-marker" },
	{ LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING, "LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING",
	  "security-warning" },
	{ LATTICE_TIMELINE_ITEM_KIND_GAME, "LATTICE_TIMELINE_ITEM_KIND_GAME", "game" },
	{ 0, NULL, NULL }
};

static const GEnumValue send_state_values[] = {
	{ LATTICE_SEND_STATE_SENDING, "LATTICE_SEND_STATE_SENDING", "sending" },
	{ LATTICE_SEND_STATE_SENT, "LATTICE_SEND_STATE_SENT", "sent" },
	{ LATTICE_SEND_STATE_FAILED, "LATTICE_SEND_STATE_FAILED", "failed" },
	{ 0, NULL, NULL }
};

static const GEnumValue verification_values[] = {
	{ LATTICE_VERIFICATION_NONE, "LATTICE_VERIFICATION_NONE", "none" },
	{ LATTICE_VERIFICATION_VERIFIED, "LATTICE_VERIFICATION_VERIFIED", "verified" },
	{ LATTICE_VERIFICATION_UNVERIFIED, "LATTICE_VERIFICATION_UNVERIFIED", "unverified" },
	{ LATTICE_VERIFICATION_UNKNOWN_DEVICE, "LATTICE_VERIFICATION_UNKNOWN_DEVICE", "unknown-device" },
	{ LATTICE_VERIFICATION_UNTRUSTED_FORWARDED, "LATTICE_VERIFICATION_UNTRUSTED_FORWARDED", "untrusted-forwarded" },
	{ LATTICE_VERIFICATION_UNDECRYPTABLE, "LATTICE_VERIFICATION_UNDECRYPTABLE", "undecryptable" },
	{ 0, NULL, NULL }
};

static const GEnumValue trust_values[] = {
	{ LATTICE_TRUST_LEVEL_NONE, "LATTICE_TRUST_LEVEL_NONE", "none" },
	{ LATTICE_TRUST_LEVEL_VERIFIED, "LATTICE_TRUST_LEVEL_VERIFIED", "verified" },
	{ LATTICE_TRUST_LEVEL_UNVERIFIED, "LATTICE_TRUST_LEVEL_UNVERIFIED", "unverified" },
	{ LATTICE_TRUST_LEVEL_IDENTITY_CHANGED, "LATTICE_TRUST_LEVEL_IDENTITY_CHANGED", "identity-changed" },
	{ 0, NULL, NULL }
};

static const GEnumValue relation_values[] = {
	{ LATTICE_EVENT_RELATION_NONE, "LATTICE_EVENT_RELATION_NONE", "none" },
	{ LATTICE_EVENT_RELATION_REPLACE, "LATTICE_EVENT_RELATION_REPLACE", "replace" },
	{ LATTICE_EVENT_RELATION_ANNOTATION, "LATTICE_EVENT_RELATION_ANNOTATION", "annotation" },
	{ LATTICE_EVENT_RELATION_REDACTION, "LATTICE_EVENT_RELATION_REDACTION", "redaction" },
	{ 0, NULL, NULL }
};

/**
 * lattice_timeline_item_kind_get_type:
 *
 * Returns: the #GType of #LatticeTimelineItemKind
 */
GType
lattice_timeline_item_kind_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeTimelineItemKind"),
		                                              kind_values));
	return (GType)id;
}

/**
 * lattice_send_state_get_type:
 *
 * Returns: the #GType of #LatticeSendState
 */
GType
lattice_send_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeSendState"),
		                                              send_state_values));
	return (GType)id;
}

/**
 * lattice_verification_get_type:
 *
 * Returns: the #GType of #LatticeVerification
 */
GType
lattice_verification_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeVerification"),
		                                              verification_values));
	return (GType)id;
}

/**
 * lattice_verification_describe:
 * @verification: a #LatticeVerification
 *
 * What a message badge means, as one line of plain text a frontend shows
 * in a tooltip or a status line.
 *
 * Returns: (transfer none): a static string; empty for
 *   %LATTICE_VERIFICATION_NONE
 */
const gchar *
lattice_verification_describe(
	LatticeVerification verification
){
	switch (verification)
	{
	case LATTICE_VERIFICATION_VERIFIED:
		return "Encrypted by a verified session";
	case LATTICE_VERIFICATION_UNVERIFIED:
		return "Encrypted by a session its owner has not verified";
	case LATTICE_VERIFICATION_UNKNOWN_DEVICE:
		return "Encrypted by an unknown or deleted session: the sender cannot be confirmed";
	case LATTICE_VERIFICATION_UNTRUSTED_FORWARDED:
		return "The key came from a backup or another session: the sender cannot be confirmed";
	case LATTICE_VERIFICATION_UNDECRYPTABLE:
		return "This message could not be decrypted";
	case LATTICE_VERIFICATION_NONE:
	default:
		return "";
	}
}

/**
 * lattice_trust_level_get_type:
 *
 * Returns: the #GType of #LatticeTrustLevel
 */
GType
lattice_trust_level_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeTrustLevel"), trust_values));
	return (GType)id;
}

/**
 * lattice_trust_level_describe:
 * @level: a #LatticeTrustLevel
 *
 * What a room or member shield means, as one line of plain text.
 *
 * Returns: (transfer none): a static string
 */
const gchar *
lattice_trust_level_describe(
	LatticeTrustLevel level
){
	switch (level)
	{
	case LATTICE_TRUST_LEVEL_VERIFIED:
		return "Encrypted; every session is verified";
	case LATTICE_TRUST_LEVEL_UNVERIFIED:
		return "Encrypted; some sessions are not verified";
	case LATTICE_TRUST_LEVEL_IDENTITY_CHANGED:
		return "Someone's encryption identity changed: verify them again";
	case LATTICE_TRUST_LEVEL_NONE:
	default:
		return "Not encrypted";
	}
}

/**
 * lattice_event_relation_get_type:
 *
 * Returns: the #GType of #LatticeEventRelation
 */
GType
lattice_event_relation_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeEventRelation"),
		                                              relation_values));
	return (GType)id;
}

/* ── LatticeEventData ────────────────────────────────────────────────── */

G_DEFINE_BOXED_TYPE(LatticeEventData, lattice_event_data, lattice_event_data_copy, lattice_event_data_free)

/**
 * lattice_event_data_new:
 * @event_id: (nullable): the event id; %NULL for a local echo
 * @sender: the sender's user id
 * @timestamp_ms: `origin_server_ts` in milliseconds
 * @kind: what kind of row it is
 *
 * Returns: (transfer full): new event data, everything else empty
 */
LatticeEventData *
lattice_event_data_new(
	const gchar             *event_id,
	const gchar             *sender,
	gint64                   timestamp_ms,
	LatticeTimelineItemKind  kind
){
	LatticeEventData *data;

	data = g_new0(LatticeEventData, 1);
	data->event_id = g_strdup(event_id);
	data->sender = g_strdup(sender);
	data->timestamp_ms = timestamp_ms;
	data->kind = kind;
	data->relation = LATTICE_EVENT_RELATION_NONE;
	data->verification = LATTICE_VERIFICATION_NONE;
	return data;
}

/**
 * lattice_event_data_copy:
 * @data: event data
 *
 * Returns: (transfer full): a deep copy
 */
LatticeEventData *
lattice_event_data_copy(
	const LatticeEventData *data
){
	LatticeEventData *copy;

	g_return_val_if_fail(data != NULL, NULL);
	copy = g_new0(LatticeEventData, 1);
	*copy = *data;
	copy->event_id = g_strdup(data->event_id);
	copy->txn_id = g_strdup(data->txn_id);
	copy->sender = g_strdup(data->sender);
	copy->sender_name = g_strdup(data->sender_name);
	copy->avatar_mxc = g_strdup(data->avatar_mxc);
	copy->body = g_strdup(data->body);
	copy->formatted_body = g_strdup(data->formatted_body);
	copy->reply_to = g_strdup(data->reply_to);
	copy->thread_root = g_strdup(data->thread_root);
	copy->relates_to = g_strdup(data->relates_to);
	copy->reaction_key = g_strdup(data->reaction_key);
	copy->reaction_shortcode = g_strdup(data->reaction_shortcode);
	copy->media_mxc = g_strdup(data->media_mxc);
	copy->media_mimetype = g_strdup(data->media_mimetype);
	copy->media_blurhash = g_strdup(data->media_blurhash);
	copy->media_filename = g_strdup(data->media_filename);
	copy->verification_detail = g_strdup(data->verification_detail);
	copy->geo_uri = g_strdup(data->geo_uri);
	copy->forward_room_id = g_strdup(data->forward_room_id);
	copy->forward_event_id = g_strdup(data->forward_event_id);
	copy->mentions = g_strdupv(data->mentions);
	copy->waveform = (data->waveform != NULL && data->n_waveform > 0)
	                 ? g_memdup2(data->waveform, sizeof(guint16) * data->n_waveform) : NULL;
	copy->n_waveform = (copy->waveform != NULL) ? data->n_waveform : 0;
	return copy;
}

/**
 * lattice_event_data_free:
 * @data: (nullable): event data
 *
 * Frees @data and every string in it.
 */
void
lattice_event_data_free(
	LatticeEventData *data
){
	if (data == NULL)
		return;
	g_free(data->event_id);
	g_free(data->txn_id);
	g_free(data->sender);
	g_free(data->sender_name);
	g_free(data->avatar_mxc);
	g_free(data->body);
	g_free(data->formatted_body);
	g_free(data->reply_to);
	g_free(data->thread_root);
	g_free(data->relates_to);
	g_free(data->reaction_key);
	g_free(data->reaction_shortcode);
	g_free(data->media_mxc);
	g_free(data->media_mimetype);
	g_free(data->media_blurhash);
	g_free(data->media_filename);
	g_free(data->verification_detail);
	g_free(data->geo_uri);
	g_free(data->forward_room_id);
	g_free(data->forward_event_id);
	g_strfreev(data->mentions);
	g_free(data->waveform);
	g_free(data);
}

static void
replace_string(
	gchar       **slot,
	const gchar  *value
){
	gchar *copy;

	copy = g_strdup(value);
	g_free(*slot);
	*slot = copy;
}

/**
 * lattice_event_data_set_txn_id:
 * @data: event data
 * @txn_id: (nullable): the transaction id of an own event
 *
 * Sets the transaction id that matches a local echo to its remote event.
 */
void
lattice_event_data_set_txn_id(
	LatticeEventData *data,
	const gchar      *txn_id
){
	g_return_if_fail(data != NULL);
	replace_string(&data->txn_id, txn_id);
}

/**
 * lattice_event_data_set_sender_profile:
 * @data: event data
 * @display_name: (nullable): the sender's display name at the event
 * @avatar_mxc: (nullable): the sender's avatar
 *
 * Sets the sender's profile.
 */
void
lattice_event_data_set_sender_profile(
	LatticeEventData *data,
	const gchar      *display_name,
	const gchar      *avatar_mxc
){
	g_return_if_fail(data != NULL);
	replace_string(&data->sender_name, display_name);
	replace_string(&data->avatar_mxc, avatar_mxc);
}

/**
 * lattice_event_data_set_body:
 * @data: event data
 * @body: (nullable): the plain body
 * @formatted_body: (nullable): the raw `formatted_body`
 *   (`org.matrix.custom.html`), untrusted; the model sanitizes it
 *
 * Sets the content.  For an edit, these are `m.new_content`.
 */
void
lattice_event_data_set_body(
	LatticeEventData *data,
	const gchar      *body,
	const gchar      *formatted_body
){
	g_return_if_fail(data != NULL);
	replace_string(&data->body, body);
	replace_string(&data->formatted_body, formatted_body);
}

/**
 * lattice_event_data_set_reply:
 * @data: event data
 * @reply_to: (nullable): the event this replies to (`m.in_reply_to`)
 * @thread_root: (nullable): the thread root (`m.thread`)
 *
 * Sets the reply and thread relations, which do not stop the event from
 * being a row of its own.
 */
void
lattice_event_data_set_reply(
	LatticeEventData *data,
	const gchar      *reply_to,
	const gchar      *thread_root
){
	g_return_if_fail(data != NULL);
	replace_string(&data->reply_to, reply_to);
	replace_string(&data->thread_root, thread_root);
}

/**
 * lattice_event_data_set_relation:
 * @data: event data
 * @relation: the relation
 * @relates_to: (nullable): the target event
 * @reaction_key: (nullable): the key, for an annotation
 *
 * Makes this an edit, a reaction or a redaction of @relates_to.
 */
void
lattice_event_data_set_relation(
	LatticeEventData     *data,
	LatticeEventRelation  relation,
	const gchar          *relates_to,
	const gchar          *reaction_key
){
	g_return_if_fail(data != NULL);
	data->relation = relation;
	replace_string(&data->relates_to, relates_to);
	replace_string(&data->reaction_key, reaction_key);
}

/**
 * lattice_event_data_set_reaction_shortcode:
 * @data: event data of an annotation
 * @shortcode: (nullable): what its sender calls the custom emoji, with or
 *   without the colons around it
 *
 * The name is the sender's word: one that is no shortcode
 * (lattice_sticker_validate_shortcode()) is dropped.
 *
 * Since: 0.73.0
 */
void
lattice_event_data_set_reaction_shortcode(
	LatticeEventData *data,
	const gchar      *shortcode
){
	g_autofree gchar *name = NULL;
	gsize len = shortcode != NULL ? strlen(shortcode) : 0;

	g_return_if_fail(data != NULL);
	if (len > 2 && shortcode[0] == ':' && shortcode[len - 1] == ':')
		name = g_strndup(shortcode + 1, len - 2);
	else
		name = g_strdup(shortcode);
	replace_string(&data->reaction_shortcode, lattice_sticker_validate_shortcode(name, NULL) ? name : NULL);
}

/**
 * lattice_event_data_set_media:
 * @data: event data
 * @mxc: (nullable): the media URI
 * @mimetype: (nullable): its type
 * @size: its size in bytes
 * @width: width in pixels, or 0
 * @height: height in pixels, or 0
 * @blurhash: (nullable): the placeholder hash
 *
 * Sets the media of an image, file, audio, video or sticker.
 */
void
lattice_event_data_set_media(
	LatticeEventData *data,
	const gchar      *mxc,
	const gchar      *mimetype,
	guint64           size,
	guint             width,
	guint             height,
	const gchar      *blurhash
){
	g_return_if_fail(data != NULL);
	replace_string(&data->media_mxc, mxc);
	replace_string(&data->media_mimetype, mimetype);
	data->media_size = size;
	data->media_width = width;
	data->media_height = height;
	replace_string(&data->media_blurhash, blurhash);
}

/**
 * lattice_event_data_set_media_filename:
 * @data: event data
 * @filename: (nullable): the attachment's file name (`filename`)
 *
 * Sets the file name of an image, file, audio or video.  When the body
 * differs from it, the body is a caption (spec v1.10, "Media captions";
 * lattice_timeline_item_get_caption()).
 */
void
lattice_event_data_set_media_filename(
	LatticeEventData *data,
	const gchar      *filename
){
	g_return_if_fail(data != NULL);
	replace_string(&data->media_filename, filename);
}

/**
 * lattice_event_data_set_encryption:
 * @data: event data
 * @encrypted: whether the event was encrypted
 * @verification: trust in the sending device
 *
 * Sets the encryption flags.
 */
void
lattice_event_data_set_encryption(
	LatticeEventData    *data,
	gboolean             encrypted,
	LatticeVerification  verification
){
	g_return_if_fail(data != NULL);
	data->encrypted = encrypted;
	data->verification = verification;
}

/**
 * lattice_event_data_set_cleartext_warning:
 * @data: event data
 * @warning: whether the event should have been encrypted and was not
 *
 * Marks a message that came in clear text in an encrypted room: the
 * homeserver (and everyone it passed) could read it, and could have
 * written it in the sender's name.  Messages from before the room was
 * encrypted are not marked.
 */
void
lattice_event_data_set_cleartext_warning(
	LatticeEventData *data,
	gboolean          warning
){
	g_return_if_fail(data != NULL);
	data->cleartext_warning = warning;
}

/**
 * lattice_event_data_set_verification_detail:
 * @data: event data
 * @detail: (nullable): one line of plain text explaining the verification
 *   (why decryption failed); never message content
 *
 * Sets the verification detail.
 */
void
lattice_event_data_set_verification_detail(
	LatticeEventData *data,
	const gchar      *detail
){
	g_return_if_fail(data != NULL);
	replace_string(&data->verification_detail, detail);
}

/**
 * lattice_event_data_set_mentions:
 * @data: event data
 * @user_ids: (nullable) (array zero-terminated=1): the users an outgoing
 *   message mentions (`m.mentions.user_ids`)
 *
 * Sets the mentions; an empty list is the same as none.
 */
void
lattice_event_data_set_mentions(
	LatticeEventData    *data,
	const gchar * const *user_ids
){
	g_return_if_fail(data != NULL);
	g_clear_pointer(&data->mentions, g_strfreev);
	if (user_ids != NULL && user_ids[0] != NULL)
		data->mentions = g_strdupv((gchar **)user_ids);
}

/**
 * lattice_event_data_set_voice:
 * @data: event data
 * @duration_ms: the duration in milliseconds (negative is 0)
 * @waveform: (nullable) (array length=n_waveform): samples 0..1024
 * @n_waveform: the number of samples (at most 1024 are kept, values
 *   above 1024 are clamped)
 *
 * Marks an AUDIO row as a voice message (MSC3245) with its duration and
 * waveform.
 */
void
lattice_event_data_set_voice(
	LatticeEventData *data,
	gint64            duration_ms,
	const guint16    *waveform,
	guint             n_waveform
){
	guint i;

	g_return_if_fail(data != NULL);
	data->voice = TRUE;
	data->audio_duration_ms = MAX(duration_ms, 0);
	g_clear_pointer(&data->waveform, g_free);
	data->n_waveform = 0;
	if (waveform == NULL || n_waveform == 0)
		return;
	data->n_waveform = MIN(n_waveform, 1024u);
	data->waveform = g_new(guint16, data->n_waveform);
	for (i = 0; i < data->n_waveform; i++)
		data->waveform[i] = MIN(waveform[i], (guint16)1024);
}

/**
 * lattice_event_data_set_geo_uri:
 * @data: event data
 * @geo_uri: (nullable): the location of a LOCATION row, a `geo:` URI
 *
 * Sets the location (the timeline item validates it again before it is
 * drawn).
 */
void
lattice_event_data_set_geo_uri(
	LatticeEventData *data,
	const gchar      *geo_uri
){
	g_return_if_fail(data != NULL);
	replace_string(&data->geo_uri, geo_uri);
}

/**
 * lattice_event_data_set_forward:
 * @data: event data (an outgoing message)
 * @room_id: the room the forwarded message is in
 * @event_id: the forwarded message
 *
 * Makes @data a forward: the backend sends the original event's content
 * again (its attachment, encrypted or not, included), without its
 * relations; @data's own body and media are the local echo's.
 */
void
lattice_event_data_set_forward(
	LatticeEventData *data,
	const gchar      *room_id,
	const gchar      *event_id
){
	g_return_if_fail(data != NULL);
	replace_string(&data->forward_room_id, room_id);
	replace_string(&data->forward_event_id, event_id);
}
