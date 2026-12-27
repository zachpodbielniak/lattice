/* lattice-call.h - a room's MatrixRTC call as the frontends draw it
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_CALL_H
#define LATTICE_CALL_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "call/lattice-call-device.h"
#include "call/lattice-call-participant.h"

G_BEGIN_DECLS

/**
 * LatticeCallState:
 * @LATTICE_CALL_STATE_IDLE: not in the call (others may be: see
 *   #LatticeCall:ongoing)
 * @LATTICE_CALL_STATE_CONNECTING: joining: membership, token, signalling
 * @LATTICE_CALL_STATE_CONNECTED: in the call
 * @LATTICE_CALL_STATE_RECONNECTING: the connection dropped; retrying
 * @LATTICE_CALL_STATE_ENDED: left the call
 * @LATTICE_CALL_STATE_FAILED: joining or the connection failed; see
 *   lattice_call_get_error_message()
 *
 * Where this session is in a room's call.  Values are append-only.
 */
typedef enum
{
	LATTICE_CALL_STATE_IDLE,
	LATTICE_CALL_STATE_CONNECTING,
	LATTICE_CALL_STATE_CONNECTED,
	LATTICE_CALL_STATE_RECONNECTING,
	LATTICE_CALL_STATE_ENDED,
	LATTICE_CALL_STATE_FAILED
} LatticeCallState;

GType
lattice_call_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CALL_STATE (lattice_call_state_get_type ())

/**
 * LatticeCallIntent:
 * @LATTICE_CALL_INTENT_AUDIO: a voice call (no camera track at all)
 * @LATTICE_CALL_INTENT_VIDEO: a video call (a camera track, on or off)
 *
 * What kind of call to join.  Values are append-only.
 */
typedef enum
{
	LATTICE_CALL_INTENT_AUDIO,
	LATTICE_CALL_INTENT_VIDEO
} LatticeCallIntent;

GType
lattice_call_intent_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_CALL_INTENT (lattice_call_intent_get_type ())

#define LATTICE_TYPE_CALL (lattice_call_get_type ())

G_DECLARE_FINAL_TYPE(LatticeCall, lattice_call, LATTICE, CALL, GObject)

gboolean
lattice_call_is_supported(void);

const gchar *
lattice_call_get_room_id(
	LatticeCall *self
);

gboolean
lattice_call_get_available(
	LatticeCall *self
);

const gchar *
lattice_call_get_unavailable_reason(
	LatticeCall *self
);

LatticeCallState
lattice_call_get_state(
	LatticeCall *self
);

gboolean
lattice_call_get_joined(
	LatticeCall *self
);

LatticeCallIntent
lattice_call_get_intent(
	LatticeCall *self
);

const gchar *
lattice_call_get_error_message(
	LatticeCall *self
);

gboolean
lattice_call_get_ongoing(
	LatticeCall *self
);

gboolean
lattice_call_get_ringing(
	LatticeCall *self
);

const gchar *
lattice_call_get_caller_id(
	LatticeCall *self
);

const gchar *
lattice_call_get_caller_name(
	LatticeCall *self
);

LatticeCallIntent
lattice_call_get_ring_intent(
	LatticeCall *self
);

gboolean
lattice_call_get_encrypted(
	LatticeCall *self
);

const gchar *
lattice_call_get_encryption_label(
	LatticeCall *self
);

GListModel *
lattice_call_get_participants(
	LatticeCall *self
);

LatticeCallParticipant *
lattice_call_get_local_participant(
	LatticeCall *self
);

gchar *
lattice_call_dup_summary(
	LatticeCall *self
);

gchar *
lattice_call_dup_status_line(
	LatticeCall *self
);

gboolean
lattice_call_get_microphone_muted(
	LatticeCall *self
);

void
lattice_call_set_microphone_muted(
	LatticeCall *self,
	gboolean     muted
);

gboolean
lattice_call_get_camera_enabled(
	LatticeCall *self
);

void
lattice_call_set_camera_enabled(
	LatticeCall *self,
	gboolean     enabled
);

void
lattice_call_set_media_enabled(
	LatticeCall *self,
	gboolean     enabled
);

void
lattice_call_confirm_unencrypted(
	LatticeCall *self
);

const gchar *
lattice_call_get_foreign_call_server(
	LatticeCall *self
);

void
lattice_call_confirm_call_server(
	LatticeCall *self
);

void
lattice_call_use_own_call_server(
	LatticeCall *self
);

gboolean
lattice_call_get_asks_direct_media(
	LatticeCall *self
);

void
lattice_call_confirm_direct_media(
	LatticeCall *self
);

gboolean
lattice_call_check_join(
	LatticeCall  *self,
	GError      **error
);

void
lattice_call_join_async(
	LatticeCall         *self,
	LatticeCallIntent    intent,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_call_join_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_call_accept_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_call_accept_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_call_leave_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_call_leave_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_call_hang_up(
	LatticeCall *self
);

gboolean
lattice_call_decline(
	LatticeCall  *self,
	GError      **error
);

GListModel *
lattice_call_get_microphones(
	LatticeCall *self
);

GListModel *
lattice_call_get_cameras(
	LatticeCall *self
);

gboolean
lattice_call_select_device(
	LatticeCall        *self,
	LatticeCallDevice  *device,
	GError            **error
);

gboolean
lattice_call_get_screen_sharing(
	LatticeCall *self
);

void
lattice_call_set_display_rotation(
	gint degrees
);

gboolean
lattice_call_check_screen_share(
	LatticeCall  *self,
	GError      **error
);

void
lattice_call_set_screen_share_enabled_async(
	LatticeCall         *self,
	gboolean             enabled,
	const gchar         *parent_window,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_call_set_screen_share_enabled_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
);

LatticeCallParticipant *
lattice_call_get_presenter(
	LatticeCall *self
);

LatticeCallParticipant *
lattice_call_get_focus(
	LatticeCall *self
);

gchar *
lattice_call_dup_screen_share_notice(
	LatticeCall *self
);

gboolean
lattice_call_run_command(
	LatticeCall  *self,
	const gchar  *command,
	const gchar  *argument,
	gchar       **feedback,
	GError      **error
);

gboolean
lattice_call_is_command(
	const gchar *command
);

gboolean
lattice_call_get_recording(
	LatticeCall *self
);

void
lattice_call_start_recording_async(
	LatticeCall         *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_call_start_recording_finish(
	LatticeCall   *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_call_stop_recording(
	LatticeCall *self
);

gchar *
lattice_call_take_recording_dir(
	LatticeCall *self
);

G_END_DECLS

#endif /* LATTICE_CALL_H */
