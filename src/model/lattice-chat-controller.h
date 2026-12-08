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
lattice_chat_controller_send_attachment(
	LatticeChatController  *self,
	const gchar            *path,
	GError                **error
);

gboolean
lattice_chat_controller_send_sticker(
	LatticeChatController  *self,
	LatticeSticker         *sticker,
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

void
lattice_chat_controller_accept_unverified(
	LatticeChatController *self
);

G_END_DECLS

#endif /* LATTICE_CHAT_CONTROLLER_H */
