/* lattice-account.h - one Matrix account: sign-in, sync and its rooms
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ACCOUNT_H
#define LATTICE_ACCOUNT_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-app.h"
#include "model/lattice-room-list-model.h"
#include "model/lattice-timeline-model.h"
#include "model/lattice-chat-controller.h"
#include "account/lattice-room.h"
#include "security/lattice-security-center.h"

G_BEGIN_DECLS

/**
 * LATTICE_ACCOUNT_LOGIN_TIMEOUT_S:
 *
 * How long an SSO or OIDC sign-in waits for the browser to come back to
 * the loopback listener before it fails (seconds).
 */
#define LATTICE_ACCOUNT_LOGIN_TIMEOUT_S (300)

/**
 * LATTICE_ACCOUNT_SYNC_FIRST_ROOMS:
 *
 * Rooms the first request of a sliding sync session asks for: a small,
 * fast answer, so the room list paints at once.
 */
#define LATTICE_ACCOUNT_SYNC_FIRST_ROOMS (20)

/**
 * LATTICE_ACCOUNT_SYNC_BATCH_ROOMS:
 *
 * Rooms every following request of a first sliding sync adds, until the
 * whole room list is loaded.
 */
#define LATTICE_ACCOUNT_SYNC_BATCH_ROOMS (100)

#define LATTICE_TYPE_ACCOUNT (lattice_account_get_type ())

G_DECLARE_FINAL_TYPE(LatticeAccount, lattice_account, LATTICE, ACCOUNT, GObject)

/* ── identity and state ──────────────────────────────────────────────── */

const gchar *
lattice_account_get_user_id(
	LatticeAccount *self
);

const gchar *
lattice_account_get_homeserver(
	LatticeAccount *self
);

const gchar *
lattice_account_get_display_name(
	LatticeAccount *self
);

const gchar *
lattice_account_get_avatar_mxc(
	LatticeAccount *self
);

gchar *
lattice_account_get_label(
	LatticeAccount *self
);

LatticeSyncState
lattice_account_get_sync_state(
	LatticeAccount *self
);

gboolean
lattice_account_get_sync_loading(
	LatticeAccount *self
);

guint
lattice_account_get_sync_rooms_loaded(
	LatticeAccount *self
);

guint
lattice_account_get_sync_rooms_total(
	LatticeAccount *self
);

gdouble
lattice_account_get_sync_fraction(
	LatticeAccount *self
);

const gchar *
lattice_account_get_sync_status(
	LatticeAccount *self
);

const gchar *
lattice_account_get_error(
	LatticeAccount *self
);

gboolean
lattice_account_get_signed_in(
	LatticeAccount *self
);

const gchar *
lattice_account_get_pending_uri(
	LatticeAccount *self
);

const gchar *
lattice_account_get_sync_api(
	LatticeAccount *self
);

LatticeNotificationSettings *
lattice_account_get_notification_settings(
	LatticeAccount *self
);

LatticeSecurityCenter *
lattice_account_get_security(
	LatticeAccount *self
);

/* ── signing in and out ──────────────────────────────────────────────── */

void
lattice_account_login_password_async(
	LatticeAccount      *self,
	const gchar         *user,
	const gchar         *password,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_login_sso_async(
	LatticeAccount      *self,
	const gchar         *idp_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_login_oidc_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_login_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_restore_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_restore_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_logout_async(
	LatticeAccount      *self,
	gboolean             delete_local_data,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_logout_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_start_sync(
	LatticeAccount *self
);

void
lattice_account_stop_sync(
	LatticeAccount *self
);

/* ── rooms, timelines and members ────────────────────────────────────── */

LatticeRoomListModel *
lattice_account_get_rooms(
	LatticeAccount *self
);

LatticeTimelineModel *
lattice_account_get_timeline(
	LatticeAccount *self,
	const gchar    *room_id
);

GListModel *
lattice_account_get_members(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_list_people_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_list_people_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

GListModel *
lattice_account_get_live_locations(
	LatticeAccount *self,
	const gchar    *room_id
);

LatticeCall *
lattice_account_get_call(
	LatticeAccount *self,
	const gchar    *room_id
);

LatticeRoom *
lattice_account_get_room(
	LatticeAccount *self,
	const gchar    *room_id
);

gchar *
lattice_account_get_typing_label(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_attach_controller(
	LatticeAccount        *self,
	LatticeChatController *controller
);

void
lattice_account_open_room(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_mark_read(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_set_room_tag(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *tag,
	gboolean        add
);

void
lattice_account_set_room_groups_collapsed(
	LatticeAccount      *self,
	const gchar * const *collapsed
);

void
lattice_account_set_room_group_order(
	LatticeAccount      *self,
	const gchar * const *order
);

void
lattice_account_set_typing(
	LatticeAccount *self,
	const gchar    *room_id,
	gboolean        typing
);

gboolean
lattice_account_set_status_message(
	LatticeAccount *self,
	const gchar    *status,
	GError        **error
);

const gchar *
lattice_account_get_status_message(
	LatticeAccount *self
);

void
lattice_account_set_user_active(
	LatticeAccount *self,
	gboolean        active
);

void
lattice_account_set_stays_connected(
	LatticeAccount *self,
	gboolean        stays
);

void
lattice_account_check_connection(
	LatticeAccount *self
);

GListModel *
lattice_account_get_scheduled_messages(
	LatticeAccount *self
);

gboolean
lattice_account_send_scheduled_now(
	LatticeAccount *self,
	const gchar    *id,
	GError        **error
);

gchar *
lattice_account_cancel_scheduled(
	LatticeAccount *self,
	const gchar    *id,
	GError        **error
);

GListModel *
lattice_account_get_held_rooms(
	LatticeAccount *self
);

gboolean
lattice_account_send_held(
	LatticeAccount *self,
	const gchar    *room_id,
	GError        **error
);

gboolean
lattice_account_discard_held(
	LatticeAccount *self,
	const gchar    *room_id,
	GError        **error
);

gboolean
lattice_account_retry_decryption(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *event_id
);

gboolean
lattice_account_can_load_older(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_load_older_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	guint                limit,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_load_older_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

gboolean
lattice_account_send_text(
	LatticeAccount  *self,
	const gchar     *room_id,
	const gchar     *text,
	GError         **error
);

/* ── media ───────────────────────────────────────────────────────────── */

void
lattice_account_download_media_async(
	LatticeAccount      *self,
	const gchar         *mxc_uri,
	guint                thumbnail_width,
	guint                thumbnail_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_fetch_event_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeEventData *
lattice_account_fetch_event_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

GBytes *
lattice_account_download_media_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **mimetype,
	GError         **error
);

/* ── creating, joining, directory, profile ───────────────────────────── */

void
lattice_account_create_room_async(
	LatticeAccount      *self,
	const gchar         *name,
	const gchar         *topic,
	gboolean             public_room,
	gboolean             encrypted,
	const gchar * const *invite,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_create_dm_async(
	LatticeAccount      *self,
	const gchar         *user_id,
	gboolean             encrypted,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_join_room_async(
	LatticeAccount      *self,
	const gchar         *room_id_or_alias,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_account_room_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_query_directory_async(
	LatticeAccount      *self,
	const gchar         *server,
	const gchar         *filter,
	guint                limit,
	const gchar         *since,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_query_directory_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	gchar          **next_batch,
	GError         **error
);

void
lattice_account_set_display_name_async(
	LatticeAccount      *self,
	const gchar         *display_name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_set_avatar_async(
	LatticeAccount      *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_profile_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_H */
