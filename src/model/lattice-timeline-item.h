/* lattice-timeline-item.h - one row of a room timeline
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_TIMELINE_ITEM_H
#define LATTICE_TIMELINE_ITEM_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "model/lattice-event-data.h"
#include "model/lattice-held.h"
#include "render/lattice-rich-text.h"
#include "model/lattice-thread.h"
#include "model/lattice-poll.h"
#include "game/lattice-game.h"
#include "render/lattice-location.h"

G_BEGIN_DECLS

/* ── LatticeReaction ─────────────────────────────────────────────────── */

#define LATTICE_TYPE_REACTION (lattice_reaction_get_type ())

G_DECLARE_FINAL_TYPE(LatticeReaction, lattice_reaction, LATTICE, REACTION, GObject)

/* the most bytes of a reaction that is not a custom emoji's mxc:// URI */
#define LATTICE_REACTION_MAX_TEXT (64)

gboolean
lattice_reaction_key_is_valid(
	const gchar *key
);

const gchar *
lattice_reaction_get_key(
	LatticeReaction *self
);

const gchar *
lattice_reaction_get_image(
	LatticeReaction *self
);

guint
lattice_reaction_get_count(
	LatticeReaction *self
);

gboolean
lattice_reaction_get_mine(
	LatticeReaction *self
);

gchar **
lattice_reaction_get_senders(
	LatticeReaction *self
);

const gchar *
lattice_reaction_get_shortcode(
	LatticeReaction *self
);

/* ── LatticeTimelineItem ─────────────────────────────────────────────── */

#define LATTICE_TYPE_TIMELINE_ITEM (lattice_timeline_item_get_type ())

G_DECLARE_FINAL_TYPE(LatticeTimelineItem, lattice_timeline_item, LATTICE, TIMELINE_ITEM, GObject)

const gchar *
lattice_timeline_item_get_event_id(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_txn_id(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_sender_id(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_sender_name(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_avatar_mxc(
	LatticeTimelineItem *self
);

gint64
lattice_timeline_item_get_timestamp(
	LatticeTimelineItem *self
);

LatticeTimelineItemKind
lattice_timeline_item_get_kind(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_body(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_formatted_body(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_markup(
	LatticeTimelineItem *self
);

LatticeRichText *
lattice_timeline_item_get_rich_text(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_is_own(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_run_start(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_edited(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_big_emoji(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_reply_to(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_reply_preview(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_thread_root(
	LatticeTimelineItem *self
);

LatticeThread *
lattice_timeline_item_get_thread(
	LatticeTimelineItem *self
);

GListModel *
lattice_timeline_item_get_reactions(
	LatticeTimelineItem *self
);

const gchar * const *
lattice_timeline_item_get_read_by(
	LatticeTimelineItem *self
);

LatticeSendState
lattice_timeline_item_get_send_state(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_send_error(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_media_mxc(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_media_mimetype(
	LatticeTimelineItem *self
);

guint64
lattice_timeline_item_get_media_size(
	LatticeTimelineItem *self
);

guint
lattice_timeline_item_get_media_width(
	LatticeTimelineItem *self
);

guint
lattice_timeline_item_get_media_height(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_media_blurhash(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_media_filename(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_caption(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_encrypted(
	LatticeTimelineItem *self
);

LatticeVerification
lattice_timeline_item_get_verification(
	LatticeTimelineItem *self
);

const gchar *
lattice_timeline_item_get_verification_detail(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_cleartext_warning(
	LatticeTimelineItem *self
);

LatticeHeldState
lattice_timeline_item_get_held(
	LatticeTimelineItem *self
);

LatticeUrlPreview *
lattice_timeline_item_get_url_preview(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_get_is_voice(
	LatticeTimelineItem *self
);

gint64
lattice_timeline_item_get_audio_duration(
	LatticeTimelineItem *self
);

const guint16 *
lattice_timeline_item_get_waveform(
	LatticeTimelineItem *self,
	guint               *n_samples
);

LatticeLocation *
lattice_timeline_item_get_location(
	LatticeTimelineItem *self
);

LatticePoll *
lattice_timeline_item_get_poll(
	LatticeTimelineItem *self
);

LatticeGame *
lattice_timeline_item_get_game(
	LatticeTimelineItem *self
);

gboolean
lattice_timeline_item_is_virtual(
	LatticeTimelineItem *self
);

gchar *
lattice_timeline_item_describe_source(
	LatticeTimelineItem *self
);

G_END_DECLS

#endif /* LATTICE_TIMELINE_ITEM_H */
