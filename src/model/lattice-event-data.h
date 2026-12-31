/* lattice-event-data.h - plain input for the timeline model
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_EVENT_DATA_H
#define LATTICE_EVENT_DATA_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LatticeTimelineItemKind:
 * @LATTICE_TIMELINE_ITEM_KIND_TEXT: `m.text`
 * @LATTICE_TIMELINE_ITEM_KIND_NOTICE: `m.notice` (bots)
 * @LATTICE_TIMELINE_ITEM_KIND_EMOTE: `m.emote` ("/me")
 * @LATTICE_TIMELINE_ITEM_KIND_IMAGE: `m.image`
 * @LATTICE_TIMELINE_ITEM_KIND_FILE: `m.file`
 * @LATTICE_TIMELINE_ITEM_KIND_AUDIO: `m.audio` (voice messages included)
 * @LATTICE_TIMELINE_ITEM_KIND_VIDEO: `m.video`
 * @LATTICE_TIMELINE_ITEM_KIND_STICKER: `m.sticker`
 * @LATTICE_TIMELINE_ITEM_KIND_STATE: a state change, summarised in the body
 * @LATTICE_TIMELINE_ITEM_KIND_REDACTED: a message that was deleted
 * @LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE: an encrypted event
 *   with no key (yet)
 * @LATTICE_TIMELINE_ITEM_KIND_CALL: a call event
 * @LATTICE_TIMELINE_ITEM_KIND_POLL: a poll start
 * @LATTICE_TIMELINE_ITEM_KIND_LOCATION: `m.location`
 * @LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER: a date line the model inserts
 * @LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER: the "new messages" line the
 *   model inserts after the fully-read event
 * @LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING: a notice liblattice inserts
 *   itself (a member's encryption identity was reset); the body says what
 *   happened and what to do
 * @LATTICE_TIMELINE_ITEM_KIND_GAME: a game start (`org.lattice.game.start`);
 *   lattice_timeline_item_get_game() is the live game
 *
 * What a timeline row is.  Values are append-only.
 */
typedef enum
{
	LATTICE_TIMELINE_ITEM_KIND_TEXT,
	LATTICE_TIMELINE_ITEM_KIND_NOTICE,
	LATTICE_TIMELINE_ITEM_KIND_EMOTE,
	LATTICE_TIMELINE_ITEM_KIND_IMAGE,
	LATTICE_TIMELINE_ITEM_KIND_FILE,
	LATTICE_TIMELINE_ITEM_KIND_AUDIO,
	LATTICE_TIMELINE_ITEM_KIND_VIDEO,
	LATTICE_TIMELINE_ITEM_KIND_STICKER,
	LATTICE_TIMELINE_ITEM_KIND_STATE,
	LATTICE_TIMELINE_ITEM_KIND_REDACTED,
	LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE,
	LATTICE_TIMELINE_ITEM_KIND_CALL,
	LATTICE_TIMELINE_ITEM_KIND_POLL,
	LATTICE_TIMELINE_ITEM_KIND_LOCATION,
	LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER,
	LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER,
	LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING,
	LATTICE_TIMELINE_ITEM_KIND_GAME
} LatticeTimelineItemKind;

GType
lattice_timeline_item_kind_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_TIMELINE_ITEM_KIND (lattice_timeline_item_kind_get_type ())

/**
 * LatticeSendState:
 * @LATTICE_SEND_STATE_SENDING: a local echo waiting for the server
 * @LATTICE_SEND_STATE_SENT: on the server (every remote event)
 * @LATTICE_SEND_STATE_FAILED: sending failed; the frontend offers a retry
 *
 * Delivery state of a timeline item.  Values are append-only.
 */
typedef enum
{
	LATTICE_SEND_STATE_SENDING,
	LATTICE_SEND_STATE_SENT,
	LATTICE_SEND_STATE_FAILED
} LatticeSendState;

GType
lattice_send_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_SEND_STATE (lattice_send_state_get_type ())

/**
 * LatticeVerification:
 * @LATTICE_VERIFICATION_NONE: not encrypted, or nothing to say
 * @LATTICE_VERIFICATION_VERIFIED: sent from a device its owner verified
 * @LATTICE_VERIFICATION_UNVERIFIED: sent from a device its owner has not
 *   verified
 * @LATTICE_VERIFICATION_UNKNOWN_DEVICE: sent from a device lattice does
 *   not know (or the sender's identity cannot be established)
 * @LATTICE_VERIFICATION_UNTRUSTED_FORWARDED: decrypted with a key that was
 *   forwarded or restored from key backup: the content is genuine but the
 *   sender cannot be authenticated
 * @LATTICE_VERIFICATION_UNDECRYPTABLE: decryption failed; the item's
 *   verification detail says why
 *
 * Trust in the device that sent an encrypted event.  Values are
 * append-only.
 */
typedef enum
{
	LATTICE_VERIFICATION_NONE,
	LATTICE_VERIFICATION_VERIFIED,
	LATTICE_VERIFICATION_UNVERIFIED,
	LATTICE_VERIFICATION_UNKNOWN_DEVICE,
	LATTICE_VERIFICATION_UNTRUSTED_FORWARDED,
	LATTICE_VERIFICATION_UNDECRYPTABLE
} LatticeVerification;

GType
lattice_verification_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_VERIFICATION (lattice_verification_get_type ())

const gchar *
lattice_verification_describe(
	LatticeVerification verification
);

/**
 * LatticeTrustLevel:
 * @LATTICE_TRUST_LEVEL_NONE: not encrypted, or nothing known yet
 * @LATTICE_TRUST_LEVEL_VERIFIED: encrypted, and every device involved is
 *   verified
 * @LATTICE_TRUST_LEVEL_UNVERIFIED: encrypted, but at least one device
 *   involved is not verified
 * @LATTICE_TRUST_LEVEL_IDENTITY_CHANGED: someone's encryption identity was
 *   reset since it was last seen: verify them again
 *
 * The shield of a room or a member: what the room header, the room list
 * and the member list draw.  Values are append-only.
 */
typedef enum
{
	LATTICE_TRUST_LEVEL_NONE,
	LATTICE_TRUST_LEVEL_VERIFIED,
	LATTICE_TRUST_LEVEL_UNVERIFIED,
	LATTICE_TRUST_LEVEL_IDENTITY_CHANGED
} LatticeTrustLevel;

GType
lattice_trust_level_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_TRUST_LEVEL (lattice_trust_level_get_type ())

const gchar *
lattice_trust_level_describe(
	LatticeTrustLevel level
);

/**
 * LatticeEventRelation:
 * @LATTICE_EVENT_RELATION_NONE: an ordinary event that becomes a row
 * @LATTICE_EVENT_RELATION_REPLACE: an edit (`m.replace`); body and
 *   formatted body carry `m.new_content`
 * @LATTICE_EVENT_RELATION_ANNOTATION: a reaction (`m.annotation`) with a key
 * @LATTICE_EVENT_RELATION_REDACTION: an `m.room.redaction` of the target
 *
 * How an event relates to another one.  Values are append-only.
 */
typedef enum
{
	LATTICE_EVENT_RELATION_NONE,
	LATTICE_EVENT_RELATION_REPLACE,
	LATTICE_EVENT_RELATION_ANNOTATION,
	LATTICE_EVENT_RELATION_REDACTION
} LatticeEventRelation;

GType
lattice_event_relation_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_EVENT_RELATION (lattice_event_relation_get_type ())

typedef struct _LatticeEventData LatticeEventData;

/**
 * LatticeEventData:
 * @event_id: the event id, or %NULL for a local echo
 * @txn_id: the transaction id of an own event, or %NULL
 * @sender: the sender's user id
 * @sender_name: (nullable): the sender's display name
 * @avatar_mxc: (nullable): the sender's avatar
 * @timestamp_ms: `origin_server_ts`
 * @kind: what kind of row it is
 * @body: (nullable): the plain body (a state summary for @kind STATE)
 * @formatted_body: (nullable): the raw, untrusted `formatted_body`
 * @reply_to: (nullable): the event this replies to
 * @thread_root: (nullable): the thread this belongs to
 * @relation: how this event relates to @relates_to
 * @relates_to: (nullable): the target of @relation
 * @reaction_key: (nullable): the key of an annotation
 * @media_mxc: (nullable): media URI
 * @media_mimetype: (nullable): media type
 * @media_size: media size in bytes
 * @media_width: image or video width
 * @media_height: image or video height
 * @media_blurhash: (nullable): placeholder hash (MSC2448)
 * @encrypted: whether the event was encrypted
 * @verification: trust in the sending device
 * @verification_detail: (nullable): one line of plain text explaining
 *   @verification (why decryption failed, which device sent it)
 * @geo_uri: (nullable): for LOCATION rows, the `geo:` URI (validated)
 * @mentions: (nullable) (array zero-terminated=1): outgoing messages:
 *   the user ids for `m.mentions` (pills); %NULL for none
 * @voice: an AUDIO row that is a voice message (MSC3245)
 * @audio_duration_ms: audio duration in milliseconds, 0 unknown
 * @waveform: (nullable) (array length=n_waveform): voice messages: the
 *   waveform, samples 0..1024
 * @n_waveform: samples in @waveform (at most 1024)
 * @forward_room_id: (nullable): outgoing: a forward of a message from
 *   this room (#LatticeEventData:forward_event_id); the backend sends
 *   that event's content again
 * @forward_event_id: (nullable): outgoing: the forwarded message
 * @cleartext_warning: the event was not encrypted although its room is
 * @reaction_shortcode: (nullable): what the sender calls a reaction's custom
 *   emoji, without colons. Since: 0.72.0
 *
 * One event as the timeline model takes it: plain data with no
 * matrix-glib type in it, so the model is testable on its own.  The
 * matrix-glib bridge fills these from decrypted events.
 */
struct _LatticeEventData
{
	gchar                    *event_id;
	gchar                    *txn_id;
	gchar                    *sender;
	gchar                    *sender_name;
	gchar                    *avatar_mxc;
	gint64                    timestamp_ms;
	LatticeTimelineItemKind   kind;
	gchar                    *body;
	gchar                    *formatted_body;
	gchar                    *reply_to;
	gchar                    *thread_root;
	LatticeEventRelation      relation;
	gchar                    *relates_to;
	gchar                    *reaction_key;
	gchar                    *media_mxc;
	gchar                    *media_mimetype;
	guint64                   media_size;
	guint                     media_width;
	guint                     media_height;
	gchar                    *media_blurhash;
	gchar                    *media_filename;
	gboolean                  encrypted;
	LatticeVerification       verification;
	gchar                    *verification_detail;
	gchar                    *geo_uri;
	gchar                   **mentions;
	gboolean                  voice;
	gint64                    audio_duration_ms;
	guint16                  *waveform;
	guint                     n_waveform;
	gchar                    *forward_room_id;
	gchar                    *forward_event_id;
	gboolean                  cleartext_warning;
	gchar                    *reaction_shortcode;
};

GType
lattice_event_data_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_EVENT_DATA (lattice_event_data_get_type ())

LatticeEventData *
lattice_event_data_new(
	const gchar             *event_id,
	const gchar             *sender,
	gint64                   timestamp_ms,
	LatticeTimelineItemKind  kind
);

LatticeEventData *
lattice_event_data_copy(
	const LatticeEventData *data
);

void
lattice_event_data_free(
	LatticeEventData *data
);

void
lattice_event_data_set_txn_id(
	LatticeEventData *data,
	const gchar      *txn_id
);

void
lattice_event_data_set_sender_profile(
	LatticeEventData *data,
	const gchar      *display_name,
	const gchar      *avatar_mxc
);

void
lattice_event_data_set_body(
	LatticeEventData *data,
	const gchar      *body,
	const gchar      *formatted_body
);

void
lattice_event_data_set_reply(
	LatticeEventData *data,
	const gchar      *reply_to,
	const gchar      *thread_root
);

void
lattice_event_data_set_relation(
	LatticeEventData     *data,
	LatticeEventRelation  relation,
	const gchar          *relates_to,
	const gchar          *reaction_key
);

void
lattice_event_data_set_reaction_shortcode(
	LatticeEventData *data,
	const gchar      *shortcode
);

void
lattice_event_data_set_media(
	LatticeEventData *data,
	const gchar      *mxc,
	const gchar      *mimetype,
	guint64           size,
	guint             width,
	guint             height,
	const gchar      *blurhash
);

void
lattice_event_data_set_media_filename(
	LatticeEventData *data,
	const gchar      *filename
);

void
lattice_event_data_set_encryption(
	LatticeEventData    *data,
	gboolean             encrypted,
	LatticeVerification  verification
);

void
lattice_event_data_set_cleartext_warning(
	LatticeEventData *data,
	gboolean          warning
);

void
lattice_event_data_set_verification_detail(
	LatticeEventData *data,
	const gchar      *detail
);

void
lattice_event_data_set_mentions(
	LatticeEventData    *data,
	const gchar * const *user_ids
);

void
lattice_event_data_set_voice(
	LatticeEventData *data,
	gint64            duration_ms,
	const guint16    *waveform,
	guint             n_waveform
);

void
lattice_event_data_set_geo_uri(
	LatticeEventData *data,
	const gchar      *geo_uri
);

void
lattice_event_data_set_forward(
	LatticeEventData *data,
	const gchar      *room_id,
	const gchar      *event_id
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeEventData, lattice_event_data_free)

G_END_DECLS

#endif /* LATTICE_EVENT_DATA_H */
