/* lattice-chat-controller.h - what the composer's actions do in one room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CHAT_CONTROLLER_H
#define LATTICE_CHAT_CONTROLLER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "model/lattice-timeline-model.h"
#include "model/lattice-composer-completion.h"
#include "model/lattice-draft-store.h"
#include "render/lattice-org.h"
#include "sticker/lattice-sticker.h"

G_BEGIN_DECLS

/**
 * LATTICE_CHAT_MAX_MESSAGE_BYTES:
 *
 * Longest message body sent, in bytes, after commands and plugins.  A
 * Matrix event is at most 64 KiB of JSON and carries the body and its
 * HTML rendering, so the body gets half.
 */
#define LATTICE_CHAT_MAX_MESSAGE_BYTES (32 * 1024)

/**
 * LATTICE_CHAT_SHRUG:
 *
 * What `/shrug` puts in front of the message.
 */
#define LATTICE_CHAT_SHRUG "\xc2\xaf\\_(\xe3\x83\x84)_/\xc2\xaf"

#define LATTICE_TYPE_CHAT_CONTROLLER (lattice_chat_controller_get_type ())

G_DECLARE_FINAL_TYPE(LatticeChatController, lattice_chat_controller, LATTICE, CHAT_CONTROLLER, GObject)

LatticeChatController *
lattice_chat_controller_new(
	const gchar          *room_id,
	LatticeTimelineModel *timeline,
	LatticeConfig        *config,
	LatticePluginManager *plugins
);

const gchar *
lattice_chat_controller_get_room_id(
	LatticeChatController *self
);

LatticeTimelineModel *
lattice_chat_controller_get_timeline(
	LatticeChatController *self
);

gboolean
lattice_chat_controller_get_markdown(
	LatticeChatController *self
);

void
lattice_chat_controller_set_markdown(
	LatticeChatController *self,
	gboolean               markdown
);

LatticeComposerSyntax
lattice_chat_controller_get_syntax(
	LatticeChatController *self
);

void
lattice_chat_controller_set_syntax(
	LatticeChatController *self,
	LatticeComposerSyntax  syntax
);

void
lattice_chat_controller_set_own_name(
	LatticeChatController *self,
	const gchar           *display_name
);

gboolean
lattice_chat_controller_get_encrypted(
	LatticeChatController *self
);

void
lattice_chat_controller_set_encrypted(
	LatticeChatController *self,
	gboolean               encrypted
);

const gchar *
lattice_chat_controller_get_reply_to(
	LatticeChatController *self
);

gboolean
lattice_chat_controller_set_reply_to(
	LatticeChatController *self,
	const gchar           *event_id
);

const gchar *
lattice_chat_controller_get_editing(
	LatticeChatController *self
);

gboolean
lattice_chat_controller_start_edit(
	LatticeChatController  *self,
	const gchar            *event_id,
	gchar                 **text
);

gboolean
lattice_chat_controller_start_edit_last(
	LatticeChatController  *self,
	gchar                 **text
);

void
lattice_chat_controller_cancel(
	LatticeChatController *self
);

gchar *
lattice_chat_controller_describe_mode(
	LatticeChatController *self
);

gboolean
lattice_chat_controller_send_text(
	LatticeChatController  *self,
	const gchar            *text,
	gchar                 **feedback,
	GError                **error
);

gboolean
lattice_chat_controller_schedule_text(
	LatticeChatController  *self,
	const gchar            *text,
	gint64                  send_at,
	GError                **error
);

gboolean
lattice_chat_controller_send_notice(
	LatticeChatController  *self,
	const gchar            *text,
	GError                **error
);

gboolean
lattice_chat_controller_edit(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *text,
	GError                **error
);

gboolean
lattice_chat_controller_toggle_reaction(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *key,
	GError                **error
);

gchar *
lattice_chat_controller_find_reaction_key(
	LatticeChatController *self,
	const gchar           *text
);

gchar *
lattice_chat_controller_describe_reaction(
	LatticeChatController *self,
	const gchar           *key
);

gchar *
lattice_chat_controller_name_reaction(
	LatticeChatController *self,
	LatticeReaction       *reaction
);

gchar *
lattice_chat_controller_describe_reactors(
	LatticeChatController *self,
	LatticeReaction       *reaction,
	gsize                 *names_length
);

gboolean
lattice_chat_controller_redact(
	LatticeChatController  *self,
	const gchar            *event_id,
	const gchar            *reason,
	GError                **error
);

gboolean
lattice_chat_controller_retry(
	LatticeChatController  *self,
	const gchar            *txn_id,
	GError                **error
);

gboolean
lattice_chat_controller_discard(
	LatticeChatController  *self,
	const gchar            *txn_id,
	GError                **error
);

gboolean
lattice_chat_controller_send_attachment_with_caption(
	LatticeChatController  *self,
	const gchar            *path,
	const gchar            *caption,
	GError                **error
);

gboolean
lattice_chat_controller_send_attachment(
	LatticeChatController  *self,
	const gchar            *path,
	GError                **error
);

void
lattice_chat_controller_send_attachment_async(
	LatticeChatController *self,
	const gchar           *path,
	const gchar           *caption,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

void
lattice_chat_controller_send_voice_async(
	LatticeChatController *self,
	const gchar           *path,
	gint64                 duration_ms,
	const guint16         *waveform,
	guint                  n_waveform,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

gboolean
lattice_chat_controller_send_file_finish(
	LatticeChatController  *self,
	GAsyncResult           *result,
	GError                **error
);

gboolean
lattice_chat_controller_send_voice(
	LatticeChatController  *self,
	const gchar            *path,
	gint64                  duration_ms,
	const guint16          *waveform,
	guint                   n_waveform,
	GError                **error
);

gboolean
lattice_chat_controller_send_sticker(
	LatticeChatController  *self,
	LatticeSticker         *sticker,
	GError                **error
);

gboolean
lattice_chat_controller_can_forward(
	LatticeChatController *self,
	LatticeTimelineItem   *item
);

gboolean
lattice_chat_controller_forward(
	LatticeChatController  *self,
	LatticeTimelineItem    *item,
	const gchar            *from_room_id,
	gboolean                confirmed,
	GError                **error
);

gboolean
lattice_chat_controller_can_reply(
	LatticeChatController *self,
	LatticeTimelineItem   *item
);

gboolean
lattice_chat_controller_can_edit(
	LatticeChatController *self,
	LatticeTimelineItem   *item
);

gboolean
lattice_chat_controller_can_redact(
	LatticeChatController *self,
	LatticeTimelineItem   *item
);

LatticeTimelineItem *
lattice_chat_controller_get_last_editable(
	LatticeChatController *self
);

LatticeTimelineItem *
lattice_chat_controller_get_last_failed(
	LatticeChatController *self
);

void
lattice_chat_controller_update_completion(
	LatticeChatController     *self,
	LatticeComposerCompletion *completion
);

GListModel *
lattice_chat_controller_complete(
	LatticeChatController     *self,
	LatticeComposerCompletion *completion,
	const gchar               *text,
	gint                       cursor,
	guint                      max_results
);

void
lattice_chat_controller_set_custom_emoji(
	LatticeChatController *self,
	GListModel            *packs
);

void
lattice_chat_controller_set_members(
	LatticeChatController *self,
	GListModel            *members
);

GListModel *
lattice_chat_controller_get_custom_emoji(
	LatticeChatController *self
);

void
lattice_chat_controller_set_upload_limit(
	LatticeChatController *self,
	guint64                limit
);

guint64
lattice_chat_controller_get_upload_limit(
	LatticeChatController *self
);

void
lattice_chat_controller_set_unverified(
	LatticeChatController *self,
	const gchar           *key,
	const gchar           *description
);

const gchar *
lattice_chat_controller_get_unverified(
	LatticeChatController *self
);

const gchar *
lattice_chat_controller_get_draft(
	LatticeChatController *self,
	LatticeDraftStore     *drafts
);

gboolean
lattice_chat_controller_keep_draft(
	LatticeChatController  *self,
	LatticeDraftStore      *drafts,
	const gchar            *text,
	GError                **error
);

const gchar *
lattice_chat_controller_get_unverified_key(
	LatticeChatController *self
);

gboolean
lattice_chat_controller_accept_unverified_seen(
	LatticeChatController *self,
	const gchar           *key
);

void
lattice_chat_controller_accept_unverified(
	LatticeChatController *self
);

const gchar *
lattice_chat_controller_get_thread_root(
	LatticeChatController *self
);

void
lattice_chat_controller_set_thread_root(
	LatticeChatController *self,
	const gchar           *root_id
);

gboolean
lattice_chat_controller_send_poll(
	LatticeChatController  *self,
	const gchar            *question,
	const gchar * const    *answers,
	LatticePollKind         kind,
	guint                   max_selections,
	GError                **error
);

gboolean
lattice_chat_controller_vote_poll(
	LatticeChatController  *self,
	const gchar            *poll_event_id,
	const gchar            *answer_id,
	GError                **error
);

gboolean
lattice_chat_controller_end_poll(
	LatticeChatController  *self,
	const gchar            *poll_event_id,
	GError                **error
);

gboolean
lattice_chat_controller_start_game(
	LatticeChatController  *self,
	LatticeGameKind         kind,
	const gchar * const    *invitees,
	GError                **error
);

gboolean
lattice_chat_controller_share_location(
	LatticeChatController  *self,
	LatticeLocation        *location,
	GError                **error
);

gboolean
lattice_chat_controller_start_live_location(
	LatticeChatController  *self,
	const gchar            *description,
	gint64                  duration_ms,
	LatticeLocation        *location,
	GError                **error
);

gboolean
lattice_chat_controller_update_live_location(
	LatticeChatController  *self,
	LatticeLocation        *location,
	GError                **error
);

gboolean
lattice_chat_controller_stop_live_location(
	LatticeChatController  *self,
	GError                **error
);

G_END_DECLS

#endif /* LATTICE_CHAT_CONTROLLER_H */
