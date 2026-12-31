/* lattice-timeline-item.c - one row of a room timeline
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeTimelineItem is what a frontend draws for one row: a message
 * already rendered (sanitized HTML, Pango markup, terminal spans), its
 * sender, its reactions and receipts, its delivery and encryption state,
 * or one of the two rows the model adds itself (a day divider and the
 * unread marker).  Frontends only read it; LatticeTimelineModel changes
 * it through lattice-timeline-item-private.h and reports every change
 * with items-changed.
 */

#include "lattice.h"
#include "model/lattice-timeline-item-private.h"
#include "sticker/lattice-sticker.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

#define PREVIEW_MAX_CHARS (120)
#define NAME_MAX_CHARS    (256)

/* ── LatticeReaction ─────────────────────────────────────────────────── */

/**
 * LatticeReaction:
 *
 * One reaction key on a message: how many people reacted with it and
 * whether the user is one of them.
 */
struct _LatticeReaction
{
	GObject     parent_instance;

	gchar      *key;
	guint       count;
	gboolean    mine;
	GHashTable *senders;    /* the item's set, ref */
	gchar      *shortcode;  /* what a sender calls the custom emoji, or NULL */
};

G_DEFINE_FINAL_TYPE(LatticeReaction, lattice_reaction, G_TYPE_OBJECT)

enum
{
	R_PROP_0,
	R_PROP_KEY,
	R_PROP_COUNT,
	R_PROP_MINE,
	R_N_PROPS
};

static GParamSpec *r_props[R_N_PROPS];

static void
lattice_reaction_finalize(
	GObject *object
){
	g_free(LATTICE_REACTION(object)->key);
	g_free(LATTICE_REACTION(object)->shortcode);
	g_clear_pointer(&LATTICE_REACTION(object)->senders, g_hash_table_unref);
	G_OBJECT_CLASS(lattice_reaction_parent_class)->finalize(object);
}

static void
lattice_reaction_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeReaction *self;

	self = LATTICE_REACTION(object);
	switch (prop_id)
	{
	case R_PROP_KEY:
		g_value_set_string(value, self->key);
		break;
	case R_PROP_COUNT:
		g_value_set_uint(value, self->count);
		break;
	case R_PROP_MINE:
		g_value_set_boolean(value, self->mine);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_reaction_class_init(
	LatticeReactionClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_reaction_finalize;
	object_class->get_property = lattice_reaction_get_property;

	/**
	 * LatticeReaction:key:
	 *
	 * The reaction key (usually an emoji), control characters removed.
	 */
	r_props[R_PROP_KEY] = g_param_spec_string("key", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeReaction:count:
	 *
	 * How many distinct senders reacted with the key.
	 */
	r_props[R_PROP_COUNT] = g_param_spec_uint("count", NULL, NULL, 0, G_MAXUINT, 0,
	                                          G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                          G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeReaction:mine:
	 *
	 * Whether the user reacted with the key.
	 */
	r_props[R_PROP_MINE] = g_param_spec_boolean("mine", NULL, NULL, FALSE,
	                                            G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY |
	                                            G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, R_N_PROPS, r_props);
}

static void
lattice_reaction_init(
	LatticeReaction *self
){
}

/**
 * lattice_reaction_get_key:
 * @self: a #LatticeReaction
 *
 * Returns: (transfer none): the key
 */
const gchar *
lattice_reaction_get_key(
	LatticeReaction *self
){
	g_return_val_if_fail(LATTICE_IS_REACTION(self), NULL);
	return self->key;
}

/**
 * lattice_reaction_get_image:
 * @self: a #LatticeReaction
 *
 * A reaction with a custom emoji has the emoji's picture as its key.
 *
 * Returns: (transfer none) (nullable): the picture's valid `mxc://` URI, or
 *   %NULL for a reaction of text (an emoji)
 */
const gchar *
lattice_reaction_get_image(
	LatticeReaction *self
){
	g_return_val_if_fail(LATTICE_IS_REACTION(self), NULL);
	return lattice_sticker_validate_mxc_uri(self->key, NULL) ? self->key : NULL;
}

/**
 * lattice_reaction_key_is_valid:
 * @key: (nullable): what to react with
 *
 * Whether lattice sends @key as a reaction: a short text without control
 * characters (an emoji, at most %LATTICE_REACTION_MAX_TEXT bytes), or a
 * custom emoji's valid `mxc://` URI.
 *
 * Returns: %TRUE if it is
 */
gboolean
lattice_reaction_key_is_valid(
	const gchar *key
){
	const gchar *p;

	if (key == NULL || *key == '\0' || !g_utf8_validate(key, -1, NULL))
		return FALSE;
	if (g_ascii_strncasecmp(key, "mxc:", 4) == 0)
		return lattice_sticker_validate_mxc_uri(key, NULL);
	for (p = key; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (g_unichar_iscntrl(g_utf8_get_char(p)))
			return FALSE;
	}
	return strlen(key) <= LATTICE_REACTION_MAX_TEXT;
}

/**
 * lattice_reaction_get_count:
 * @self: a #LatticeReaction
 *
 * Returns: the number of senders
 */
guint
lattice_reaction_get_count(
	LatticeReaction *self
){
	g_return_val_if_fail(LATTICE_IS_REACTION(self), 0);
	return self->count;
}

/**
 * lattice_reaction_get_mine:
 * @self: a #LatticeReaction
 *
 * Returns: whether the user is one of the senders
 */
gboolean
lattice_reaction_get_mine(
	LatticeReaction *self
){
	g_return_val_if_fail(LATTICE_IS_REACTION(self), FALSE);
	return self->mine;
}

/**
 * lattice_reaction_get_senders:
 * @self: a #LatticeReaction
 *
 * Who reacted with the key, in no order.
 * lattice_chat_controller_describe_reactors() has their names.
 *
 * Returns: (transfer full) (array zero-terminated=1): their user ids
 *
 * Since: 0.72.0
 */
gchar **
lattice_reaction_get_senders(
	LatticeReaction *self
){
	GHashTableIter iter;
	gpointer sender;
	gchar **senders;
	guint n = 0;

	g_return_val_if_fail(LATTICE_IS_REACTION(self), NULL);
	senders = g_new0(gchar *, (self->senders != NULL ? g_hash_table_size(self->senders) : 0) + 1);
	if (self->senders != NULL)
	{
		g_hash_table_iter_init(&iter, self->senders);
		while (g_hash_table_iter_next(&iter, &sender, NULL))
			senders[n++] = g_strdup(sender);
	}
	return senders;
}

/**
 * lattice_reaction_get_shortcode:
 * @self: a #LatticeReaction
 *
 * What someone who reacted calls the custom emoji: their word, for a
 * picture none of the user's packs has.  The name to show is
 * lattice_chat_controller_name_reaction().
 *
 * Returns: (transfer none) (nullable): the valid shortcode without colons,
 *   or %NULL when nobody said
 *
 * Since: 0.72.0
 */
const gchar *
lattice_reaction_get_shortcode(
	LatticeReaction *self
){
	g_return_val_if_fail(LATTICE_IS_REACTION(self), NULL);
	return self->shortcode;
}

/* ── LatticeTimelineItem ─────────────────────────────────────────────── */

/**
 * LatticeTimelineItem:
 *
 * One row of a #LatticeTimelineModel.  Read-only; the model changes it
 * and reports each change with #GListModel::items-changed.
 */
struct _LatticeTimelineItem
{
	GObject                  parent_instance;

	gchar                   *event_id;
	gchar                   *txn_id;
	gchar                   *sender_id;
	gchar                   *sender_name;
	gchar                   *avatar_mxc;
	gint64                   timestamp;
	LatticeTimelineItemKind  kind;
	gchar                   *body;
	gboolean                 has_html;
	gchar                   *formatted_source; /* the formatted_body rendered (for lattice_timeline_item_rerender()) */
	LatticeRichText         *rich;
	gboolean                 is_own;
	gboolean                 run_start;
	gboolean                 edited;
	gint64                   edit_ts;
	gboolean                 big_emoji;
	gchar                   *reply_to;
	gchar                   *reply_preview;
	gchar                   *thread_root;
	LatticeThread           *thread;           /* the thread this item is the root of */
	GListStore              *reactions;
	GHashTable              *reaction_senders; /* key -> set of senders */
	GStrv                    read_by;
	LatticeSendState         send_state;
	gchar                   *send_error;
	gchar                   *media_mxc;
	gchar                   *media_mimetype;
	guint64                  media_size;
	guint                    media_width;
	guint                    media_height;
	gchar                   *media_blurhash;
	gchar                   *media_filename;
	gboolean                 encrypted;
	gboolean                 cleartext_warning;
	LatticeHeldState         held;
	LatticeVerification      verification;
	gchar                   *verification_detail;
	LatticeLocation         *location;         /* LOCATION rows with a valid geo: URI */
	LatticeUrlPreview       *url_preview;      /* security.url_previews, set by the bridge */
	gboolean                 voice;            /* an AUDIO row that is a voice message */
	gint64                   audio_duration;   /* ms, 0 unknown */
	guint16                 *waveform;         /* voice: 0..1024 each */
	guint                    n_waveform;
	LatticePoll             *poll;             /* POLL rows, set by the model */
	LatticeGame             *game;             /* GAME rows, set by the model */
};

G_DEFINE_FINAL_TYPE(LatticeTimelineItem, lattice_timeline_item, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_EVENT_ID,
	PROP_TXN_ID,
	PROP_SENDER_ID,
	PROP_SENDER_NAME,
	PROP_AVATAR_MXC,
	PROP_TIMESTAMP,
	PROP_KIND,
	PROP_BODY,
	PROP_FORMATTED_BODY,
	PROP_MARKUP,
	PROP_RICH_TEXT,
	PROP_IS_OWN,
	PROP_RUN_START,
	PROP_EDITED,
	PROP_BIG_EMOJI,
	PROP_REPLY_TO,
	PROP_REPLY_PREVIEW,
	PROP_THREAD_ROOT,
	PROP_REACTIONS,
	PROP_READ_BY,
	PROP_SEND_STATE,
	PROP_MEDIA_MXC,
	PROP_MEDIA_MIMETYPE,
	PROP_MEDIA_SIZE,
	PROP_MEDIA_WIDTH,
	PROP_MEDIA_HEIGHT,
	PROP_MEDIA_BLURHASH,
	PROP_ENCRYPTED,
	PROP_VERIFICATION,
	PROP_SEND_ERROR,
	PROP_VERIFICATION_DETAIL,
	PROP_THREAD,
	PROP_POLL,
	PROP_GAME,
	PROP_CLEARTEXT_WARNING,
	PROP_HELD,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_timeline_item_finalize(
	GObject *object
){
	LatticeTimelineItem *self;

	self = LATTICE_TIMELINE_ITEM(object);
	g_free(self->event_id);
	g_free(self->txn_id);
	g_free(self->sender_id);
	g_free(self->sender_name);
	g_free(self->avatar_mxc);
	g_free(self->body);
	g_clear_object(&self->rich);
	g_free(self->reply_to);
	g_free(self->reply_preview);
	g_free(self->thread_root);
	g_clear_object(&self->thread);
	g_clear_object(&self->reactions);
	g_clear_pointer(&self->reaction_senders, g_hash_table_unref);
	g_strfreev(self->read_by);
	g_free(self->media_mxc);
	g_free(self->media_mimetype);
	g_free(self->media_blurhash);
	g_free(self->media_filename);
	g_free(self->formatted_source);
	g_free(self->send_error);
	g_free(self->verification_detail);
	g_clear_object(&self->location);
	g_clear_object(&self->url_preview);
	g_free(self->waveform);
	g_clear_object(&self->poll);
	g_clear_object(&self->game);
	G_OBJECT_CLASS(lattice_timeline_item_parent_class)->finalize(object);
}

static void
lattice_timeline_item_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeTimelineItem *self;

	self = LATTICE_TIMELINE_ITEM(object);
	switch (prop_id)
	{
	case PROP_EVENT_ID:
		g_value_set_string(value, self->event_id);
		break;
	case PROP_TXN_ID:
		g_value_set_string(value, self->txn_id);
		break;
	case PROP_SENDER_ID:
		g_value_set_string(value, self->sender_id);
		break;
	case PROP_SENDER_NAME:
		g_value_set_string(value, self->sender_name);
		break;
	case PROP_AVATAR_MXC:
		g_value_set_string(value, self->avatar_mxc);
		break;
	case PROP_TIMESTAMP:
		g_value_set_int64(value, self->timestamp);
		break;
	case PROP_KIND:
		g_value_set_enum(value, self->kind);
		break;
	case PROP_BODY:
		g_value_set_string(value, self->body);
		break;
	case PROP_FORMATTED_BODY:
		g_value_set_string(value, lattice_timeline_item_get_formatted_body(self));
		break;
	case PROP_MARKUP:
		g_value_set_string(value, lattice_timeline_item_get_markup(self));
		break;
	case PROP_RICH_TEXT:
		g_value_set_object(value, self->rich);
		break;
	case PROP_IS_OWN:
		g_value_set_boolean(value, self->is_own);
		break;
	case PROP_RUN_START:
		g_value_set_boolean(value, self->run_start);
		break;
	case PROP_EDITED:
		g_value_set_boolean(value, self->edited);
		break;
	case PROP_BIG_EMOJI:
		g_value_set_boolean(value, self->big_emoji);
		break;
	case PROP_REPLY_TO:
		g_value_set_string(value, self->reply_to);
		break;
	case PROP_REPLY_PREVIEW:
		g_value_set_string(value, self->reply_preview);
		break;
	case PROP_THREAD_ROOT:
		g_value_set_string(value, self->thread_root);
		break;
	case PROP_THREAD:
		g_value_set_object(value, self->thread);
		break;
	case PROP_POLL:
		g_value_set_object(value, self->poll);
		break;
	case PROP_GAME:
		g_value_set_object(value, self->game);
		break;
	case PROP_REACTIONS:
		g_value_set_object(value, self->reactions);
		break;
	case PROP_READ_BY:
		g_value_set_boxed(value, self->read_by);
		break;
	case PROP_SEND_STATE:
		g_value_set_enum(value, self->send_state);
		break;
	case PROP_SEND_ERROR:
		g_value_set_string(value, self->send_error);
		break;
	case PROP_MEDIA_MXC:
		g_value_set_string(value, self->media_mxc);
		break;
	case PROP_MEDIA_MIMETYPE:
		g_value_set_string(value, self->media_mimetype);
		break;
	case PROP_MEDIA_SIZE:
		g_value_set_uint64(value, self->media_size);
		break;
	case PROP_MEDIA_WIDTH:
		g_value_set_uint(value, self->media_width);
		break;
	case PROP_MEDIA_HEIGHT:
		g_value_set_uint(value, self->media_height);
		break;
	case PROP_MEDIA_BLURHASH:
		g_value_set_string(value, self->media_blurhash);
		break;
	case PROP_ENCRYPTED:
		g_value_set_boolean(value, self->encrypted);
		break;
	case PROP_VERIFICATION:
		g_value_set_enum(value, self->verification);
		break;
	case PROP_VERIFICATION_DETAIL:
		g_value_set_string(value, self->verification_detail);
		break;
	case PROP_CLEARTEXT_WARNING:
		g_value_set_boolean(value, self->cleartext_warning);
		break;
	case PROP_HELD:
		g_value_set_enum(value, self->held);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

#define RO (G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS)

static void
lattice_timeline_item_class_init(
	LatticeTimelineItemClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_timeline_item_finalize;
	object_class->get_property = lattice_timeline_item_get_property;

	/**
	 * LatticeTimelineItem:event-id:
	 *
	 * The event id; %NULL for a local echo not yet sent and for rows the
	 * model adds.
	 */
	props[PROP_EVENT_ID] = g_param_spec_string("event-id", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:txn-id:
	 *
	 * The transaction id of an own message, or %NULL.
	 */
	props[PROP_TXN_ID] = g_param_spec_string("txn-id", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:sender-id:
	 *
	 * The sender's user id.
	 */
	props[PROP_SENDER_ID] = g_param_spec_string("sender-id", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:sender-name:
	 *
	 * The sender's display name (the user id when there is none), with
	 * control characters removed.  Plain text: escape it for markup.
	 */
	props[PROP_SENDER_NAME] = g_param_spec_string("sender-name", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:avatar-mxc:
	 *
	 * The sender's avatar, or %NULL.
	 */
	props[PROP_AVATAR_MXC] = g_param_spec_string("avatar-mxc", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:timestamp:
	 *
	 * Milliseconds since the epoch.
	 */
	props[PROP_TIMESTAMP] = g_param_spec_int64("timestamp", NULL, NULL, G_MININT64, G_MAXINT64, 0, RO);
	/**
	 * LatticeTimelineItem:kind:
	 *
	 * What the row is.
	 */
	props[PROP_KIND] = g_param_spec_enum("kind", NULL, NULL, LATTICE_TYPE_TIMELINE_ITEM_KIND,
	                                     LATTICE_TIMELINE_ITEM_KIND_TEXT, RO);
	/**
	 * LatticeTimelineItem:body:
	 *
	 * The plain body (the label of a day divider); %NULL when redacted.
	 */
	props[PROP_BODY] = g_param_spec_string("body", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:formatted-body:
	 *
	 * The sanitized HTML of an event that carried a `formatted_body`, or
	 * %NULL.
	 */
	props[PROP_FORMATTED_BODY] = g_param_spec_string("formatted-body", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:markup:
	 *
	 * Balanced Pango markup of the content.
	 */
	props[PROP_MARKUP] = g_param_spec_string("markup", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:rich-text:
	 *
	 * The rendered content (plain text, spans, markup, HTML).
	 */
	props[PROP_RICH_TEXT] = g_param_spec_object("rich-text", NULL, NULL, LATTICE_TYPE_RICH_TEXT, RO);
	/**
	 * LatticeTimelineItem:is-own:
	 *
	 * Whether the user sent it.
	 */
	props[PROP_IS_OWN] = g_param_spec_boolean("is-own", NULL, NULL, FALSE, RO);
	/**
	 * LatticeTimelineItem:run-start:
	 *
	 * Whether it starts a run (draws avatar and name).
	 */
	props[PROP_RUN_START] = g_param_spec_boolean("run-start", NULL, NULL, TRUE, RO);
	/**
	 * LatticeTimelineItem:edited:
	 *
	 * Whether an edit replaced the content.
	 */
	props[PROP_EDITED] = g_param_spec_boolean("edited", NULL, NULL, FALSE, RO);
	/**
	 * LatticeTimelineItem:big-emoji:
	 *
	 * Whether the body is only a few emoji, to draw large.
	 */
	props[PROP_BIG_EMOJI] = g_param_spec_boolean("big-emoji", NULL, NULL, FALSE, RO);
	/**
	 * LatticeTimelineItem:reply-to:
	 *
	 * The event this replies to, or %NULL.
	 */
	props[PROP_REPLY_TO] = g_param_spec_string("reply-to", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:reply-preview:
	 *
	 * "Name: first line" of the replied-to event when it is loaded.
	 */
	props[PROP_REPLY_PREVIEW] = g_param_spec_string("reply-preview", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:thread-root:
	 *
	 * The thread root, or %NULL.
	 */
	props[PROP_THREAD_ROOT] = g_param_spec_string("thread-root", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:reactions:
	 *
	 * A #GListModel of #LatticeReaction, in order of first use.
	 */
	props[PROP_REACTIONS] = g_param_spec_object("reactions", NULL, NULL, G_TYPE_LIST_MODEL, RO);
	/**
	 * LatticeTimelineItem:read-by:
	 *
	 * User ids whose read receipt is on this row.
	 */
	props[PROP_READ_BY] = g_param_spec_boxed("read-by", NULL, NULL, G_TYPE_STRV, RO);
	/**
	 * LatticeTimelineItem:send-state:
	 *
	 * Delivery state.
	 */
	props[PROP_SEND_STATE] = g_param_spec_enum("send-state", NULL, NULL, LATTICE_TYPE_SEND_STATE,
	                                           LATTICE_SEND_STATE_SENT, RO);
	/**
	 * LatticeTimelineItem:send-error:
	 *
	 * Why a message in state %LATTICE_SEND_STATE_FAILED was not sent
	 * (plain text, no secrets), or %NULL.
	 */
	props[PROP_SEND_ERROR] = g_param_spec_string("send-error", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:media-mxc:
	 *
	 * The media address, or %NULL: an `mxc://` URI for
	 * lattice_app_download_media_async().  An encrypted attachment's has
	 * `#k=` and a digest of its key behind the URI, which is how the
	 * download knows this message's key: pass it on as it is, and cut it
	 * at the `#` where a plain `mxc://` URI is wanted.
	 */
	props[PROP_MEDIA_MXC] = g_param_spec_string("media-mxc", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:media-mimetype:
	 *
	 * The media type, or %NULL.
	 */
	props[PROP_MEDIA_MIMETYPE] = g_param_spec_string("media-mimetype", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:media-size:
	 *
	 * The media size in bytes.
	 */
	props[PROP_MEDIA_SIZE] = g_param_spec_uint64("media-size", NULL, NULL, 0, G_MAXUINT64, 0, RO);
	/**
	 * LatticeTimelineItem:media-width:
	 *
	 * The media width, or 0.
	 */
	props[PROP_MEDIA_WIDTH] = g_param_spec_uint("media-width", NULL, NULL, 0, G_MAXUINT, 0, RO);
	/**
	 * LatticeTimelineItem:media-height:
	 *
	 * The media height, or 0.
	 */
	props[PROP_MEDIA_HEIGHT] = g_param_spec_uint("media-height", NULL, NULL, 0, G_MAXUINT, 0, RO);
	/**
	 * LatticeTimelineItem:media-blurhash:
	 *
	 * A valid placeholder hash, or %NULL (invalid hashes are dropped).
	 */
	props[PROP_MEDIA_BLURHASH] = g_param_spec_string("media-blurhash", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:encrypted:
	 *
	 * Whether the event was encrypted.
	 */
	props[PROP_ENCRYPTED] = g_param_spec_boolean("encrypted", NULL, NULL, FALSE, RO);
	/**
	 * LatticeTimelineItem:verification:
	 *
	 * Trust in the sending device.
	 */
	props[PROP_VERIFICATION] = g_param_spec_enum("verification", NULL, NULL, LATTICE_TYPE_VERIFICATION,
	                                             LATTICE_VERIFICATION_NONE, RO);
	/**
	 * LatticeTimelineItem:verification-detail:
	 *
	 * One line of plain text explaining #LatticeTimelineItem:verification
	 * (why decryption failed), or %NULL.
	 */
	props[PROP_VERIFICATION_DETAIL] = g_param_spec_string("verification-detail", NULL, NULL, NULL, RO);
	/**
	 * LatticeTimelineItem:thread:
	 *
	 * The thread this message is the root of (its summary: reply count,
	 * newest reply), or %NULL.
	 */
	props[PROP_THREAD] = g_param_spec_object("thread", NULL, NULL, LATTICE_TYPE_THREAD, RO);
	/**
	 * LatticeTimelineItem:poll:
	 *
	 * The poll a poll start event carries (votes, counts, whether it
	 * ended), or %NULL.  Notified when the poll is attached and whenever
	 * it changes (a vote, the end), so a row bound to the item redraws.
	 */
	props[PROP_POLL] = g_param_spec_object("poll", NULL, NULL, LATTICE_TYPE_POLL, RO);
	/**
	 * LatticeTimelineItem:game:
	 *
	 * The game a game start event carries (lattice-game.h), or %NULL.
	 * Notified when it is attached and whenever it changes (a move, a
	 * card), so a row bound to the item redraws.
	 */
	props[PROP_GAME] = g_param_spec_object("game", NULL, NULL, LATTICE_TYPE_GAME, RO);
	/**
	 * LatticeTimelineItem:cleartext-warning:
	 *
	 * The message came in clear text although its room is encrypted: the
	 * homeserver could read it and could have written it.  Show it with a
	 * warning; #LatticeTimelineItem:verification-detail says it in words.
	 */
	props[PROP_CLEARTEXT_WARNING] = g_param_spec_boolean("cleartext-warning", NULL, NULL, FALSE, RO);
	/**
	 * LatticeTimelineItem:held:
	 *
	 * A message of an earlier run that was not sent before lattice ended.
	 * It is in state %LATTICE_SEND_STATE_FAILED and goes out only when the
	 * user says so (lattice_chat_controller_retry(),
	 * lattice_chat_controller_discard(), or for a whole room
	 * lattice_account_send_held(), lattice_account_discard_held()).
	 */
	props[PROP_HELD] = g_param_spec_enum("held", NULL, NULL, LATTICE_TYPE_HELD_STATE, LATTICE_HELD_STATE_NONE, RO);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_timeline_item_init(
	LatticeTimelineItem *self
){
	self->run_start = TRUE;
	self->send_state = LATTICE_SEND_STATE_SENT;
	self->reactions = g_list_store_new(LATTICE_TYPE_REACTION);
	self->reaction_senders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
	                                               (GDestroyNotify)g_hash_table_unref);
	self->read_by = g_new0(gchar *, 1);
}

/* ── private construction and mutation ───────────────────────────────── */

/* Untrusted short text (names, keys): valid, no controls, bounded. */
static gchar *
clean_short(
	const gchar *text,
	glong        max_chars
){
	g_autofree gchar *valid = NULL;
	gchar *clean;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	clean = lattice_rich_strip_controls(valid, -1);
	if (g_utf8_strlen(clean, -1) > max_chars)
	{
		gchar *cut;

		cut = g_utf8_substring(clean, 0, max_chars);
		g_free(clean);
		clean = cut;
	}
	return clean;
}

static void
set_string(
	gchar       **slot,
	const gchar  *value
){
	gchar *copy;

	copy = g_strdup(value);
	g_free(*slot);
	*slot = copy;
}

/*
 * render_content:
 *
 * The rich text of a body: the sanitized formatted_body when there is
 * one, the linkified plain body otherwise.
 */
static void
render_content(
	LatticeTimelineItem *self,
	const gchar         *body,
	const gchar         *formatted_body,
	const gchar         *mono
){
	gchar *source = g_strdup(formatted_body);  /* @formatted_body may be the field itself */

	g_clear_object(&self->rich);
	g_free(self->body);
	self->body = (body != NULL) ? g_utf8_make_valid(body, -1) : NULL;
	g_free(self->formatted_source);
	self->formatted_source = source;
	self->has_html = (formatted_body != NULL);
	if (formatted_body != NULL)
		self->rich = lattice_html_sanitize(formatted_body, -1, mono);
	else
		self->rich = lattice_rich_text_new_from_plain(self->body, -1, mono);
	self->big_emoji = (self->kind == LATTICE_TIMELINE_ITEM_KIND_TEXT &&
	                   lattice_text_is_big_emoji(lattice_rich_text_get_text(self->rich)));
}

/* Whether @preview is of what the row says now: a text of some kind whose
 * first link is the previewed one. */
static gboolean
preview_fits(
	LatticeTimelineItem *self,
	LatticeUrlPreview   *preview
){
	g_autofree gchar *link = NULL;

	if (self->body == NULL || (self->kind != LATTICE_TIMELINE_ITEM_KIND_TEXT &&
	    self->kind != LATTICE_TIMELINE_ITEM_KIND_NOTICE && self->kind != LATTICE_TIMELINE_ITEM_KIND_EMOTE))
		return FALSE;
	link = lattice_url_preview_find_link(self->body);
	return g_strcmp0(link, lattice_url_preview_get_url(preview)) == 0;
}

/* The row's text changed: a preview of what it no longer says goes. */
static void
drop_stale_preview(
	LatticeTimelineItem *self
){
	if (self->url_preview != NULL && !preview_fits(self, self->url_preview))
		g_clear_object(&self->url_preview);
}

/*
 * lattice_timeline_item_load:
 *
 * (Re)loads everything an event determines.  Reactions, receipts, the
 * run flag and the reply preview belong to the model and survive.
 */
void
lattice_timeline_item_load(
	LatticeTimelineItem    *self,
	const LatticeEventData *data,
	const gchar            *own_user_id,
	const gchar            *monospace_family
){
	g_autofree gchar *name = NULL;

	set_string(&self->event_id, data->event_id);
	if (data->txn_id != NULL)
		set_string(&self->txn_id, data->txn_id);
	set_string(&self->sender_id, data->sender);
	name = clean_short((data->sender_name != NULL && *data->sender_name != '\0') ? data->sender_name : data->sender,
	                   NAME_MAX_CHARS);
	set_string(&self->sender_name, name);
	set_string(&self->avatar_mxc, data->avatar_mxc);
	self->timestamp = data->timestamp_ms;
	self->kind = data->kind;
	self->is_own = (own_user_id != NULL && g_strcmp0(own_user_id, data->sender) == 0);
	set_string(&self->reply_to, data->reply_to);
	set_string(&self->thread_root, data->thread_root);
	set_string(&self->media_mxc, data->media_mxc);
	set_string(&self->media_mimetype, data->media_mimetype);
	self->media_size = data->media_size;
	self->media_width = data->media_width;
	self->media_height = data->media_height;
	set_string(&self->media_blurhash, lattice_blurhash_is_valid(data->media_blurhash) ? data->media_blurhash : NULL);
	g_clear_pointer(&self->media_filename, g_free);
	if (data->media_filename != NULL)
		self->media_filename = g_utf8_make_valid(data->media_filename, -1);  /* as the body: compared to it */
	self->encrypted = data->encrypted;
	self->cleartext_warning = data->cleartext_warning;
	self->verification = data->verification;
	/* voice messages: the waveform was clamped when the data was made */
	self->voice = data->voice && self->kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO;
	self->audio_duration = MAX(data->audio_duration_ms, 0);
	g_clear_pointer(&self->waveform, g_free);
	self->n_waveform = 0;
	if (self->voice && data->waveform != NULL && data->n_waveform > 0)
	{
		guint i;

		self->n_waveform = MIN(data->n_waveform, (guint)LATTICE_VOICE_WAVEFORM_MAX);
		self->waveform = g_new(guint16, self->n_waveform);
		for (i = 0; i < self->n_waveform; i++)
			self->waveform[i] = MIN(data->waveform[i], (guint16)LATTICE_VOICE_WAVEFORM_MAX);
	}
	set_string(&self->verification_detail, data->verification_detail);
	/* a location is drawn only from a geo: URI that parses (untrusted) */
	g_clear_object(&self->location);
	if (data->geo_uri != NULL && self->kind == LATTICE_TIMELINE_ITEM_KIND_LOCATION)
		self->location = lattice_location_new_from_geo_uri(data->geo_uri, data->body, NULL);
	self->edited = FALSE;
	self->edit_ts = 0;
	if (self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
		render_content(self, NULL, NULL, monospace_family);
	else
		render_content(self, data->body, data->formatted_body, monospace_family);
	drop_stale_preview(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BODY]);
}

LatticeTimelineItem *
lattice_timeline_item_new_from_event(
	const LatticeEventData *data,
	const gchar            *own_user_id,
	const gchar            *monospace_family
){
	LatticeTimelineItem *self;

	self = g_object_new(LATTICE_TYPE_TIMELINE_ITEM, NULL);
	lattice_timeline_item_load(self, data, own_user_id, monospace_family);
	return self;
}

LatticeTimelineItem *
lattice_timeline_item_new_virtual(
	LatticeTimelineItemKind  kind,
	gint64                   timestamp_ms,
	const gchar             *label
){
	LatticeTimelineItem *self;

	self = g_object_new(LATTICE_TYPE_TIMELINE_ITEM, NULL);
	self->kind = kind;
	self->timestamp = timestamp_ms;
	render_content(self, label, NULL, NULL);
	self->big_emoji = FALSE;
	return self;
}

gboolean
lattice_timeline_item_set_run_start(
	LatticeTimelineItem *self,
	gboolean             run_start
){
	if (self->run_start == run_start)
		return FALSE;
	self->run_start = run_start;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RUN_START]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_label(
	LatticeTimelineItem *self,
	const gchar         *label
){
	if (g_strcmp0(self->body, label) == 0)
		return FALSE;
	render_content(self, label, NULL, NULL);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BODY]);
	return TRUE;
}

/*
 * lattice_timeline_item_apply_edit:
 *
 * An m.replace: the model has already checked the sender.  Edits apply in
 * timestamp order, so an older edit arriving late (back-pagination) does
 * not undo a newer one.  A redacted message cannot be edited back.
 */
gboolean
lattice_timeline_item_apply_edit(
	LatticeTimelineItem    *self,
	const LatticeEventData *edit,
	const gchar            *monospace_family
){
	if (self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
		return FALSE;
	/* an encrypted message is only edited by an encrypted edit: the
	 * sender of a plaintext event cannot be authenticated, so a server
	 * could otherwise put words in a verified message */
	if (self->encrypted && !edit->encrypted)
		return FALSE;
	if (self->edited && edit->timestamp_ms < self->edit_ts)
		return FALSE;
	render_content(self, edit->body, edit->formatted_body, monospace_family);
	drop_stale_preview(self);
	self->edited = TRUE;
	self->edit_ts = edit->timestamp_ms;
	/* the badge shows the weaker trust: what is on screen now came from
	 * the edit's device, so a verified original keeps "verified" only
	 * when the edit is verified too */
	if (self->encrypted && self->verification == LATTICE_VERIFICATION_VERIFIED &&
	    edit->verification != LATTICE_VERIFICATION_VERIFIED)
	{
		self->verification = edit->verification;
		set_string(&self->verification_detail, edit->verification_detail != NULL
		                                       ? edit->verification_detail : "The edit came from a session that is not verified");
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VERIFICATION]);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VERIFICATION_DETAIL]);
	}
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BODY]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_EDITED]);
	return TRUE;
}

/*
 * lattice_timeline_item_redact:
 *
 * Everything the sender wrote goes: body, media, reply, reactions.
 */
gboolean
lattice_timeline_item_redact(
	LatticeTimelineItem *self
){
	if (self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
		return FALSE;
	self->kind = LATTICE_TIMELINE_ITEM_KIND_REDACTED;
	render_content(self, NULL, NULL, NULL);
	self->edited = FALSE;
	g_clear_pointer(&self->media_mxc, g_free);
	g_clear_pointer(&self->media_mimetype, g_free);
	g_clear_pointer(&self->media_blurhash, g_free);
	g_clear_pointer(&self->media_filename, g_free);
	g_clear_pointer(&self->waveform, g_free);
	g_clear_object(&self->url_preview);
	self->n_waveform = 0;
	self->voice = FALSE;
	self->audio_duration = 0;
	self->media_size = 0;
	self->media_width = 0;
	self->media_height = 0;
	g_clear_pointer(&self->reply_to, g_free);
	g_clear_pointer(&self->reply_preview, g_free);
	g_list_store_remove_all(self->reactions);
	g_hash_table_remove_all(self->reaction_senders);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_KIND]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BODY]);
	return TRUE;
}

static LatticeReaction *
find_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	guint               *position
){
	guint i;
	guint n;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->reactions));
	for (i = 0; i < n; i++)
	{
		LatticeReaction *r;

		r = g_list_model_get_item(G_LIST_MODEL(self->reactions), i);
		g_object_unref(r); /* the store keeps it alive */
		if (strcmp(r->key, key) == 0)
		{
			if (position != NULL)
				*position = i;
			return r;
		}
	}
	return NULL;
}

/* Brings the LatticeReaction for @key in line with its sender set. */
static void
sync_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	gboolean             mine_changed,
	gboolean             mine
){
	GHashTable *senders;
	LatticeReaction *r;
	guint pos;
	guint count;

	senders = g_hash_table_lookup(self->reaction_senders, key);
	count = (senders != NULL) ? g_hash_table_size(senders) : 0;
	r = find_reaction(self, key, &pos);
	if (count == 0)
	{
		if (r != NULL)
			g_list_store_remove(self->reactions, pos);
		g_hash_table_remove(self->reaction_senders, key);
		return;
	}
	if (r == NULL)
	{
		r = g_object_new(LATTICE_TYPE_REACTION, NULL);
		r->key = g_strdup(key);
		r->count = count;
		r->mine = mine_changed && mine;
		r->senders = g_hash_table_ref(senders);
		g_list_store_append(self->reactions, r);
		g_object_unref(r);
		return;
	}
	if (r->count != count)
	{
		r->count = count;
		g_object_notify_by_pspec(G_OBJECT(r), r_props[R_PROP_COUNT]);
	}
	if (mine_changed && r->mine != mine)
	{
		r->mine = mine;
		g_object_notify_by_pspec(G_OBJECT(r), r_props[R_PROP_MINE]);
	}
}

/* A reaction's key as it is kept.  A custom emoji's is a URI, which is
 * longer than any text may be and worth nothing when it is cut. */
static gchar *
clean_key(
	const gchar *key
){
	return lattice_sticker_validate_mxc_uri(key, NULL) ? g_strdup(key) : clean_short(key, LATTICE_REACTION_MAX_TEXT);
}

/*
 * lattice_timeline_item_add_reaction:
 *
 * One sender counts once per key, however many annotations they send.
 * @shortcode is a valid one or NULL.
 */
gboolean
lattice_timeline_item_add_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	const gchar         *sender,
	const gchar         *shortcode,
	gboolean             mine
){
	g_autofree gchar *clean = NULL;
	GHashTable *senders;
	LatticeReaction *r;

	if (key == NULL || sender == NULL || self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
		return FALSE;
	clean = clean_key(key);
	if (*clean == '\0')
		return FALSE;
	senders = g_hash_table_lookup(self->reaction_senders, clean);
	if (senders == NULL)
	{
		senders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
		g_hash_table_insert(self->reaction_senders, g_strdup(clean), senders);
	}
	if (!g_hash_table_add(senders, g_strdup(sender)))
		return FALSE;
	sync_reaction(self, clean, mine, TRUE);
	r = find_reaction(self, clean, NULL);
	/* the first name given stays: nobody renames another's reaction */
	if (r != NULL && r->shortcode == NULL && lattice_reaction_get_image(r) != NULL)
		r->shortcode = g_strdup(shortcode);
	/* a row on screen follows notify, not the list in it */
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_REACTIONS]);
	return TRUE;
}

gboolean
lattice_timeline_item_remove_reaction(
	LatticeTimelineItem *self,
	const gchar         *key,
	const gchar         *sender,
	gboolean             mine
){
	g_autofree gchar *clean = NULL;
	GHashTable *senders;

	if (key == NULL || sender == NULL)
		return FALSE;
	clean = clean_key(key);
	senders = g_hash_table_lookup(self->reaction_senders, clean);
	if (senders == NULL || !g_hash_table_remove(senders, sender))
		return FALSE;
	sync_reaction(self, clean, mine, FALSE);
	/* a row on screen follows notify, not the list in it */
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_REACTIONS]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_read_by(
	LatticeTimelineItem *self,
	GPtrArray           *users
){
	guint i;
	gboolean same;

	same = (g_strv_length(self->read_by) == users->len);
	for (i = 0; same && i < users->len; i++)
		same = (strcmp(self->read_by[i], users->pdata[i]) == 0);
	if (same)
		return FALSE;
	g_strfreev(self->read_by);
	self->read_by = g_new0(gchar *, users->len + 1);
	for (i = 0; i < users->len; i++)
		self->read_by[i] = g_strdup(users->pdata[i]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_READ_BY]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_send_state(
	LatticeTimelineItem *self,
	LatticeSendState     state
){
	if (self->send_state == state)
		return FALSE;
	self->send_state = state;
	if (state != LATTICE_SEND_STATE_FAILED && self->send_error != NULL)
	{
		g_clear_pointer(&self->send_error, g_free);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SEND_ERROR]);
	}
	/* sent after all, or on its way: nobody holds it any more */
	if (state != LATTICE_SEND_STATE_FAILED)
		lattice_timeline_item_set_held(self, LATTICE_HELD_STATE_NONE);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SEND_STATE]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_held(
	LatticeTimelineItem *self,
	LatticeHeldState     held
){
	if (self->held == held)
		return FALSE;
	self->held = held;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HELD]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_send_error(
	LatticeTimelineItem *self,
	const gchar         *reason
){
	if (g_strcmp0(self->send_error, reason) == 0)
		return FALSE;
	g_free(self->send_error);
	self->send_error = g_strdup(reason);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SEND_ERROR]);
	return TRUE;
}

gboolean
lattice_timeline_item_set_reply_preview(
	LatticeTimelineItem *self,
	const gchar         *preview
){
	if (g_strcmp0(self->reply_preview, preview) == 0)
		return FALSE;
	set_string(&self->reply_preview, preview);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_REPLY_PREVIEW]);
	return TRUE;
}

/*
 * lattice_timeline_item_dup_preview:
 *
 * "Name: first line of the text", bounded, for the quote above a reply.
 */
gchar *
lattice_timeline_item_dup_preview(
	LatticeTimelineItem *self
){
	const gchar *text;
	const gchar *nl;
	g_autofree gchar *line = NULL;
	g_autofree gchar *clean = NULL;

	if (self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
		return g_strdup_printf("%s: (deleted)", self->sender_name);
	text = (self->rich != NULL) ? lattice_rich_text_get_text(self->rich) : "";
	nl = strchr(text, '\n');
	line = (nl != NULL) ? g_strndup(text, nl - text) : g_strdup(text);
	clean = clean_short(line, PREVIEW_MAX_CHARS);
	return g_strdup_printf("%s: %s", self->sender_name, clean);
}

/* ── getters ─────────────────────────────────────────────────────────── */

/**
 * lattice_timeline_item_get_event_id:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the event id
 */
const gchar *
lattice_timeline_item_get_event_id(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->event_id;
}

/**
 * lattice_timeline_item_get_txn_id:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the transaction id of an own message
 */
const gchar *
lattice_timeline_item_get_txn_id(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->txn_id;
}

/**
 * lattice_timeline_item_get_sender_id:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the sender's user id
 */
const gchar *
lattice_timeline_item_get_sender_id(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->sender_id;
}

/**
 * lattice_timeline_item_get_sender_name:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the display name (plain text)
 */
const gchar *
lattice_timeline_item_get_sender_name(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->sender_name;
}

/**
 * lattice_timeline_item_get_avatar_mxc:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the sender's avatar
 */
const gchar *
lattice_timeline_item_get_avatar_mxc(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->avatar_mxc;
}

/**
 * lattice_timeline_item_get_timestamp:
 * @self: a #LatticeTimelineItem
 *
 * Returns: milliseconds since the epoch
 */
gint64
lattice_timeline_item_get_timestamp(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), 0);
	return self->timestamp;
}

/**
 * lattice_timeline_item_get_kind:
 * @self: a #LatticeTimelineItem
 *
 * Returns: what the row is
 */
LatticeTimelineItemKind
lattice_timeline_item_get_kind(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), LATTICE_TIMELINE_ITEM_KIND_TEXT);
	return self->kind;
}

/**
 * lattice_timeline_item_get_body:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the plain body, or a divider's label
 */
const gchar *
lattice_timeline_item_get_body(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->body;
}

/**
 * lattice_timeline_item_get_formatted_body:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the sanitized HTML, when the event
 *   had a `formatted_body`
 */
const gchar *
lattice_timeline_item_get_formatted_body(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return (self->has_html && self->rich != NULL) ? lattice_rich_text_get_html(self->rich) : NULL;
}

/**
 * lattice_timeline_item_get_markup:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none): balanced Pango markup of the content
 */
const gchar *
lattice_timeline_item_get_markup(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return (self->rich != NULL) ? lattice_rich_text_get_markup(self->rich) : "";
}

/**
 * lattice_timeline_item_get_rich_text:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none): the rendered content
 */
LatticeRichText *
lattice_timeline_item_get_rich_text(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->rich;
}

/**
 * lattice_timeline_item_get_is_own:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether the user sent it
 */
gboolean
lattice_timeline_item_get_is_own(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->is_own;
}

/**
 * lattice_timeline_item_get_run_start:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether it starts a run
 */
gboolean
lattice_timeline_item_get_run_start(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), TRUE);
	return self->run_start;
}

/**
 * lattice_timeline_item_get_edited:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether the content was edited
 */
gboolean
lattice_timeline_item_get_edited(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->edited;
}

/**
 * lattice_timeline_item_get_big_emoji:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether to draw the body as large emoji
 */
gboolean
lattice_timeline_item_get_big_emoji(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->big_emoji;
}

/**
 * lattice_timeline_item_get_reply_to:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the replied-to event id
 */
const gchar *
lattice_timeline_item_get_reply_to(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->reply_to;
}

/**
 * lattice_timeline_item_get_reply_preview:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): "Name: first line" of the
 *   replied-to event, when it is in the model (plain text)
 */
const gchar *
lattice_timeline_item_get_reply_preview(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->reply_preview;
}

/**
 * lattice_timeline_item_get_thread_root:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the thread root
 */
const gchar *
lattice_timeline_item_get_thread_root(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->thread_root;
}

/**
 * lattice_timeline_item_get_thread:
 * @self: a #LatticeTimelineItem
 *
 * The thread this message starts, for the summary under it ("3 replies
 * · Bob: …", lattice_thread_describe()) and to open the thread view.
 *
 * Returns: (transfer none) (nullable): the thread, or %NULL
 */
LatticeThread *
lattice_timeline_item_get_thread(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->thread;
}

/* The model's mutator: which thread this item is the root of. */
gboolean
lattice_timeline_item_set_thread(
	LatticeTimelineItem *self,
	LatticeThread       *thread
){
	if (self->thread == thread)
		return FALSE;
	g_set_object(&self->thread, thread);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_THREAD]);
	return TRUE;
}

/**
 * lattice_timeline_item_get_reactions:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none): a #GListModel of #LatticeReaction
 */
GListModel *
lattice_timeline_item_get_reactions(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return G_LIST_MODEL(self->reactions);
}

/**
 * lattice_timeline_item_get_read_by:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (array zero-terminated=1): user ids whose read
 *   receipt is on this row, sorted
 */
const gchar * const *
lattice_timeline_item_get_read_by(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return (const gchar * const *)self->read_by;
}

/**
 * lattice_timeline_item_get_send_error:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): why the message failed to send
 */
const gchar *
lattice_timeline_item_get_send_error(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->send_error;
}

/**
 * lattice_timeline_item_get_send_state:
 * @self: a #LatticeTimelineItem
 *
 * Returns: the delivery state
 */
LatticeSendState
lattice_timeline_item_get_send_state(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), LATTICE_SEND_STATE_SENT);
	return self->send_state;
}

/**
 * lattice_timeline_item_get_media_mxc:
 * @self: a #LatticeTimelineItem
 *
 * The address lattice_app_download_media_async() takes: see
 * #LatticeTimelineItem:media-mxc about encrypted attachments.
 *
 * Returns: (transfer none) (nullable): the media URI
 */
const gchar *
lattice_timeline_item_get_media_mxc(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->media_mxc;
}

/**
 * lattice_timeline_item_get_media_filename:
 * @self: a #LatticeTimelineItem
 *
 * The attachment's file name: its `filename`, else (an older client's
 * event, which has none) the body, which then is the name.
 *
 * Returns: (transfer none) (nullable): the file name
 */
const gchar *
lattice_timeline_item_get_media_filename(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->media_filename != NULL ? self->media_filename : self->body;
}

/**
 * lattice_timeline_item_get_caption:
 * @self: a #LatticeTimelineItem
 *
 * The caption of an image, file, audio or video (spec v1.10, "Media
 * captions"): the body, when the event names its file and the body
 * differs from that name.  lattice_timeline_item_get_markup() and
 * lattice_timeline_item_get_rich_text() then render it (formatted when
 * the sender formatted it).
 *
 * Returns: (transfer none) (nullable): the caption, or %NULL
 */
const gchar *
lattice_timeline_item_get_caption(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	switch (self->kind)
	{
	case LATTICE_TIMELINE_ITEM_KIND_IMAGE:
	case LATTICE_TIMELINE_ITEM_KIND_FILE:
	case LATTICE_TIMELINE_ITEM_KIND_AUDIO:
	case LATTICE_TIMELINE_ITEM_KIND_VIDEO:
		break;
	default:
		return NULL;
	}
	if (self->media_filename == NULL || self->body == NULL || *self->body == '\0' ||
	    strcmp(self->body, self->media_filename) == 0)
		return NULL;
	return self->body;
}

/**
 * lattice_timeline_item_get_media_mimetype:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): the media type
 */
const gchar *
lattice_timeline_item_get_media_mimetype(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->media_mimetype;
}

/**
 * lattice_timeline_item_get_media_size:
 * @self: a #LatticeTimelineItem
 *
 * Returns: the media size in bytes
 */
guint64
lattice_timeline_item_get_media_size(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), 0);
	return self->media_size;
}

/**
 * lattice_timeline_item_get_media_width:
 * @self: a #LatticeTimelineItem
 *
 * Returns: the media width, or 0
 */
guint
lattice_timeline_item_get_media_width(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), 0);
	return self->media_width;
}

/**
 * lattice_timeline_item_get_media_height:
 * @self: a #LatticeTimelineItem
 *
 * Returns: the media height, or 0
 */
guint
lattice_timeline_item_get_media_height(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), 0);
	return self->media_height;
}

/**
 * lattice_timeline_item_get_media_blurhash:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (transfer none) (nullable): a valid BlurHash
 */
const gchar *
lattice_timeline_item_get_media_blurhash(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->media_blurhash;
}

/**
 * lattice_timeline_item_get_encrypted:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether the event was encrypted
 */
gboolean
lattice_timeline_item_get_encrypted(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->encrypted;
}

/**
 * lattice_timeline_item_get_cleartext_warning:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether the message came in clear text although its room is
 *   encrypted (#LatticeTimelineItem:cleartext-warning)
 */
gboolean
lattice_timeline_item_get_cleartext_warning(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->cleartext_warning;
}

/**
 * lattice_timeline_item_get_held:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether the message is one an earlier run did not send, and
 *   whether it may have arrived all the same (#LatticeTimelineItem:held)
 */
LatticeHeldState
lattice_timeline_item_get_held(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), LATTICE_HELD_STATE_NONE);
	return self->held;
}

/**
 * lattice_timeline_item_get_verification:
 * @self: a #LatticeTimelineItem
 *
 * Returns: trust in the sending device
 */
LatticeVerification
lattice_timeline_item_get_verification(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), LATTICE_VERIFICATION_NONE);
	return self->verification;
}

/**
 * lattice_timeline_item_get_verification_detail:
 * @self: a #LatticeTimelineItem
 *
 * Returns: (nullable): why the verification is what it is (for example why
 *   a message could not be decrypted), one line of plain text, or %NULL
 */
const gchar *
lattice_timeline_item_get_verification_detail(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->verification_detail;
}

/**
 * lattice_timeline_item_get_url_preview:
 * @self: a #LatticeTimelineItem
 *
 * The preview of the message's first link (security.url_previews on, an
 * unencrypted room; never in an encrypted one), once the homeserver
 * answered.
 *
 * Returns: (transfer none) (nullable): the preview
 */
LatticeUrlPreview *
lattice_timeline_item_get_url_preview(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->url_preview;
}

/* The model sets it; TRUE when it changed.  One that comes late, for a text
 * that was deleted or edited meanwhile, is not taken. */
gboolean
lattice_timeline_item_set_url_preview(
	LatticeTimelineItem *self,
	LatticeUrlPreview   *preview
){
	if (self->url_preview == preview || (preview != NULL && !preview_fits(self, preview)))
		return FALSE;
	g_set_object(&self->url_preview, preview);
	return TRUE;
}

/**
 * lattice_timeline_item_get_is_voice:
 * @self: a #LatticeTimelineItem
 *
 * Returns: whether this AUDIO row is a voice message (MSC3245)
 */
gboolean
lattice_timeline_item_get_is_voice(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->voice;
}

/**
 * lattice_timeline_item_get_audio_duration:
 * @self: a #LatticeTimelineItem
 *
 * Returns: an audio message's duration in milliseconds (a voice
 *   message's, or what the sender gave for an audio file), 0 when unknown
 */
gint64
lattice_timeline_item_get_audio_duration(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), 0);
	return self->audio_duration;
}

/**
 * lattice_timeline_item_get_waveform:
 * @self: a #LatticeTimelineItem
 * @n_samples: (out): the number of samples
 *
 * A voice message's waveform (samples 0..1024, at most 1024 of them);
 * fit it to a width with lattice_voice_waveform_resample().
 *
 * Returns: (transfer none) (array length=n_samples) (nullable): the
 *   samples, %NULL when the message has none
 */
const guint16 *
lattice_timeline_item_get_waveform(
	LatticeTimelineItem *self,
	guint               *n_samples
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	g_return_val_if_fail(n_samples != NULL, NULL);
	*n_samples = self->n_waveform;
	return self->waveform;
}

/**
 * lattice_timeline_item_get_location:
 * @self: a #LatticeTimelineItem
 *
 * The place a LOCATION row shows (coordinates, description, links); %NULL
 * for other rows and for a location whose `geo:` URI is invalid (the
 * row then shows its body only).
 *
 * Returns: (transfer none) (nullable): the location
 */
LatticeLocation *
lattice_timeline_item_get_location(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->location;
}

/**
 * lattice_timeline_item_get_poll:
 * @self: a #LatticeTimelineItem
 *
 * The live poll of a POLL row: answers, tally, the own vote.  %NULL until
 * its source has built it (the row then shows the question only).
 *
 * Returns: (transfer none) (nullable): the poll
 */
LatticePoll *
lattice_timeline_item_get_poll(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->poll;
}

/* The model's mutator: the poll a POLL row shows. */
gboolean
lattice_timeline_item_set_poll(
	LatticeTimelineItem *self,
	LatticePoll         *poll
){
	if (self->poll == poll)
		return FALSE;
	g_set_object(&self->poll, poll);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_POLL]);
	return TRUE;
}

/*
 * lattice_timeline_item_poll_changed:
 *
 * The item's poll changed in place (a vote, the end): notifies
 * #LatticeTimelineItem:poll, so rows that follow the item redraw.
 */
void
lattice_timeline_item_poll_changed(
	LatticeTimelineItem *self
){
	g_return_if_fail(LATTICE_IS_TIMELINE_ITEM(self));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_POLL]);
}

/**
 * lattice_timeline_item_get_game:
 * @self: a #LatticeTimelineItem
 *
 * The live game of a GAME row: whose move, the board, the cards.  %NULL
 * until its source has built it, or when the start event could not be
 * read (an unknown game, a newer protocol: the body says so).
 *
 * Returns: (transfer none) (nullable): the game
 */
LatticeGame *
lattice_timeline_item_get_game(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	return self->game;
}

/* The model's mutator: the game a GAME row shows. */
gboolean
lattice_timeline_item_set_game(
	LatticeTimelineItem *self,
	LatticeGame         *game
){
	if (self->game == game)
		return FALSE;
	g_set_object(&self->game, game);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_GAME]);
	return TRUE;
}

/* The item's game changed in place: rows bound to it redraw. */
void
lattice_timeline_item_game_changed(
	LatticeTimelineItem *self
){
	g_return_if_fail(LATTICE_IS_TIMELINE_ITEM(self));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_GAME]);
}

/**
 * lattice_timeline_item_is_virtual:
 * @self: a #LatticeTimelineItem
 *
 * Returns: %TRUE for the rows the model adds itself (day dividers and the
 *   unread marker)
 */
gboolean
lattice_timeline_item_is_virtual(
	LatticeTimelineItem *self
){
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), FALSE);
	return self->kind == LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER ||
	       self->kind == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER;
}

/*
 * lattice_timeline_item_rerender:
 *
 * Renders the content again from what it was rendered from (the body and
 * the original formatted_body), with @mono as the code font and the
 * current LatticeRenderStyle (code colours): after the theme or the code
 * font changed.  Redacted and virtual rows have nothing to render.
 */
void
lattice_timeline_item_rerender(
	LatticeTimelineItem *self,
	const gchar         *mono
){
	g_autofree gchar *body = NULL;
	g_autofree gchar *formatted = NULL;

	g_return_if_fail(LATTICE_IS_TIMELINE_ITEM(self));
	if (self->kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED || self->kind == LATTICE_TIMELINE_ITEM_KIND_DAY_DIVIDER ||
	    self->kind == LATTICE_TIMELINE_ITEM_KIND_UNREAD_MARKER || self->rich == NULL)
		return;
	body = g_strdup(self->body);
	formatted = g_strdup(self->formatted_source);
	render_content(self, body, formatted, mono);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_BODY]);
}

/**
 * lattice_timeline_item_describe_source:
 * @self: a #LatticeTimelineItem
 *
 * What lattice holds for the message, as plain text ("View source"):
 * event id (or transaction id of a local echo), sender, kind, whether it
 * was encrypted, the media's mxc:// address, the plain body and the
 * sanitized HTML.  Everything is as lattice keeps it: decrypted, the
 * HTML already through the sanitizer; no keys and no access tokens.
 *
 * Returns: (transfer full): the text
 */
gchar *
lattice_timeline_item_describe_source(
	LatticeTimelineItem *self
){
	GString *text;
	GEnumClass *kinds;
	GEnumValue *kind;

	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(self), NULL);
	kinds = g_type_class_ref(LATTICE_TYPE_TIMELINE_ITEM_KIND);
	kind = g_enum_get_value(kinds, (gint)lattice_timeline_item_get_kind(self));
	text = g_string_new(NULL);
	g_string_append_printf(text, "event_id:  %s\n", lattice_timeline_item_get_event_id(self) != NULL
	                       ? lattice_timeline_item_get_event_id(self) : "(local echo)");
	if (lattice_timeline_item_get_txn_id(self) != NULL)
		g_string_append_printf(text, "txn_id:    %s\n", lattice_timeline_item_get_txn_id(self));
	g_string_append_printf(text, "sender:    %s\n", lattice_timeline_item_get_sender_id(self) != NULL
	                       ? lattice_timeline_item_get_sender_id(self) : "");
	g_string_append_printf(text, "kind:      %s\n", kind != NULL ? kind->value_nick : "?");
	g_string_append_printf(text, "encrypted: %s\n", lattice_timeline_item_get_encrypted(self) ? "yes"
	                       : lattice_timeline_item_get_cleartext_warning(self) ? "no, although the room is" : "no");
	if (lattice_timeline_item_get_media_mxc(self) != NULL)
		g_string_append_printf(text, "media:     %s\n", lattice_timeline_item_get_media_mxc(self));
	g_string_append_printf(text, "\nbody:\n%s\n", lattice_timeline_item_get_body(self) != NULL
	                       ? lattice_timeline_item_get_body(self) : "");
	if (lattice_timeline_item_get_formatted_body(self) != NULL)
		g_string_append_printf(text, "\nformatted_body (sanitized):\n%s\n",
		                       lattice_timeline_item_get_formatted_body(self));
	g_type_class_unref(kinds);
	return g_string_free(text, FALSE);
}
