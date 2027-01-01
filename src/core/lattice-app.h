/* lattice-app.h - the client core every frontend drives
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_APP_H
#define LATTICE_APP_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "model/lattice-room-list-model.h"
#include "model/lattice-timeline-model.h"
#include "model/lattice-chat-controller.h"
#include "model/lattice-draft-store.h"
#include "call/lattice-call.h"
#include "theme/lattice-theme.h"

G_BEGIN_DECLS

/**
 * LatticeSyncState:
 * @LATTICE_SYNC_STATE_SIGNED_OUT: no account
 * @LATTICE_SYNC_STATE_OFFLINE: an account that does not reach a server
 *   (the offline demo, or no network)
 * @LATTICE_SYNC_STATE_CONNECTING: the first sync is running
 * @LATTICE_SYNC_STATE_SYNCING: catching up after a gap
 * @LATTICE_SYNC_STATE_ONLINE: up to date
 *
 * What the status line says about the connection.  Values are
 * append-only.
 */
typedef enum
{
	LATTICE_SYNC_STATE_SIGNED_OUT,
	LATTICE_SYNC_STATE_OFFLINE,
	LATTICE_SYNC_STATE_CONNECTING,
	LATTICE_SYNC_STATE_SYNCING,
	LATTICE_SYNC_STATE_ONLINE
} LatticeSyncState;

GType
lattice_sync_state_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_SYNC_STATE (lattice_sync_state_get_type ())

const gchar *
lattice_sync_state_get_label(
	LatticeSyncState state
);

#define LATTICE_TYPE_APP (lattice_app_get_type ())

G_DECLARE_FINAL_TYPE(LatticeApp, lattice_app, LATTICE, APP, GObject)

LatticeApp *
lattice_app_new(
	LatticeConfig *config
);

LatticeConfig *
lattice_app_get_config(
	LatticeApp *self
);

LatticeBackendRegistry *
lattice_app_get_backends(
	LatticeApp *self
);

LatticeTheme *
lattice_app_get_theme(
	LatticeApp *self
);

GListModel *
lattice_app_list_themes(
	LatticeApp *self
);

gboolean
lattice_app_get_room_muted(
	LatticeApp  *self,
	const gchar *room_id
);

gboolean
lattice_app_set_room_muted(
	LatticeApp   *self,
	const gchar  *room_id,
	gboolean      muted,
	GError      **error
);

gboolean
lattice_app_get_space_muted(
	LatticeApp  *self,
	const gchar *space_id
);

gboolean
lattice_app_set_space_muted(
	LatticeApp   *self,
	const gchar  *space_id,
	gboolean      muted,
	GError      **error
);

gboolean
lattice_app_set_theme(
	LatticeApp   *self,
	const gchar  *nick,
	GError      **error
);

void
lattice_app_import_theme_async(
	LatticeApp              *self,
	GFile                   *file,
	LatticeThemeImportFlags  flags,
	GCancellable            *cancellable,
	GAsyncReadyCallback      callback,
	gpointer                 user_data
);

gchar *
lattice_app_import_theme_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_app_remove_theme_async(
	LatticeApp          *self,
	const gchar         *nick,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_app_remove_theme_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_app_set_theme_dir(
	LatticeApp  *self,
	const gchar *dir
);

LatticePluginManager *
lattice_app_get_plugins(
	LatticeApp *self
);

LatticeStickerStore *
lattice_app_get_stickers(
	LatticeApp *self
);

LatticeBackend *
lattice_app_select_backend(
	LatticeApp   *self,
	const gchar  *cli_choice,
	gchar       **notice,
	GError      **error
);

gboolean
lattice_app_wants_demo(
	LatticeApp *self,
	gboolean    cli_demo
);

void
lattice_app_activate_demo(
	LatticeApp *self
);

gboolean
lattice_app_get_demo(
	LatticeApp *self
);

LatticeSyncState
lattice_app_get_sync_state(
	LatticeApp *self
);

const gchar *
lattice_app_get_sync_status(
	LatticeApp *self
);

gdouble
lattice_app_get_sync_fraction(
	LatticeApp *self
);

const gchar *
lattice_app_get_own_user_id(
	LatticeApp *self
);

gchar *
lattice_app_get_account_label(
	LatticeApp *self
);

LatticeRoomListModel *
lattice_app_get_rooms(
	LatticeApp *self
);

LatticeTimelineModel *
lattice_app_get_timeline(
	LatticeApp  *self,
	const gchar *room_id
);

GListModel *
lattice_app_get_people(
	LatticeApp *self
);

void
lattice_app_list_share_rooms_async(
	LatticeApp          *self,
	guint                max,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_app_list_share_rooms_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

gchar *
lattice_app_merge_shared_text(
	const gchar *draft,
	const gchar *subject,
	const gchar *text
);

GListModel *
lattice_app_get_members(
	LatticeApp  *self,
	const gchar *room_id
);

LatticeCall *
lattice_app_get_call(
	LatticeApp  *self,
	const gchar *room_id
);

LatticeCall *
lattice_app_get_active_call(
	LatticeApp *self
);

void
lattice_app_leave_calls(
	LatticeApp *self
);

gboolean
lattice_app_demo_ring(
	LatticeApp  *self,
	const gchar *room_id
);

GListModel *
lattice_app_get_live_locations(
	LatticeApp  *self,
	const gchar *room_id
);

LatticeChatController *
lattice_app_get_chat_controller(
	LatticeApp  *self,
	const gchar *room_id
);

LatticeNotificationSettings *
lattice_app_get_notification_settings(
	LatticeApp *self
);

LatticeDraftStore *
lattice_app_get_drafts(
	LatticeApp *self
);

LatticeAccountManager *
lattice_app_get_accounts(
	LatticeApp *self
);

LatticeAppLock *
lattice_app_get_app_lock(
	LatticeApp *self
);

LatticeAccount *
lattice_app_get_active_account(
	LatticeApp *self
);

void
lattice_app_set_notifier(
	LatticeApp      *self,
	LatticeNotifier *notifier
);

LatticeRoom *
lattice_app_get_room(
	LatticeApp  *self,
	const gchar *room_id
);

gboolean
lattice_app_get_room_media_hidden(
	LatticeApp  *self,
	const gchar *room_id
);

gboolean
lattice_app_set_room_media_hidden(
	LatticeApp   *self,
	const gchar  *room_id,
	gboolean      hidden,
	GError      **error
);

gboolean
lattice_app_get_media_shown(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
);

void
lattice_app_show_media(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
);

gboolean
lattice_app_can_animate_in_room(
	LatticeApp  *self,
	const gchar *room_id
);

void
lattice_app_open_room(
	LatticeApp  *self,
	const gchar *room_id
);

guint
lattice_app_mark_all_read(
	LatticeApp  *self,
	const gchar *space_id
);

void
lattice_app_mark_read(
	LatticeApp  *self,
	const gchar *room_id
);

void
lattice_app_set_typing(
	LatticeApp  *self,
	const gchar *room_id,
	gboolean     typing
);

gchar *
lattice_app_get_typing_label(
	LatticeApp  *self,
	const gchar *room_id
);

gboolean
lattice_app_can_load_older(
	LatticeApp  *self,
	const gchar *room_id
);

gboolean
lattice_app_set_status_message(
	LatticeApp  *self,
	const gchar *status,
	GError     **error
);

void
lattice_app_set_user_active(
	LatticeApp *self,
	gboolean    active
);

void
lattice_app_set_stays_connected(
	LatticeApp *self,
	gboolean    stays
);

void
lattice_app_check_connection(
	LatticeApp *self
);

GListModel *
lattice_app_get_scheduled_messages(
	LatticeApp *self
);

gboolean
lattice_app_send_scheduled_now(
	LatticeApp  *self,
	const gchar *id,
	GError     **error
);

gchar *
lattice_app_cancel_scheduled(
	LatticeApp  *self,
	const gchar *id,
	GError     **error
);

gboolean
lattice_app_retry_decryption(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *event_id
);

void
lattice_app_load_older(
	LatticeApp  *self,
	const gchar *room_id
);

void
lattice_app_load_older_async(
	LatticeApp          *self,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_app_load_older_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

LatticeSecurityCenter *
lattice_app_get_security(
	LatticeApp *self
);

void
lattice_app_fetch_event_async(
	LatticeApp          *self,
	const gchar         *room_id,
	const gchar         *event_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeTimelineItem *
lattice_app_fetch_event_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

void
lattice_app_download_media_async(
	LatticeApp          *self,
	const gchar         *mxc_uri,
	guint                thumbnail_width,
	guint                thumbnail_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GBytes *
lattice_app_download_media_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	gchar        **mimetype,
	GError       **error
);

GListModel *
lattice_app_get_threads(
	LatticeApp  *self,
	const gchar *room_id
);

void
lattice_app_refresh_threads(
	LatticeApp  *self,
	const gchar *room_id
);

LatticeTimelineModel *
lattice_app_get_thread_timeline(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
);

LatticeChatController *
lattice_app_get_thread_controller(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
);

void
lattice_app_mark_thread_read(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
);

gboolean
lattice_app_can_load_older_thread(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
);

void
lattice_app_load_older_thread(
	LatticeApp  *self,
	const gchar *room_id,
	const gchar *root_id
);

GListModel *
lattice_app_get_sticker_packs(
	LatticeApp          *self,
	const gchar         *room_id,
	LatticeStickerUsage  usage
);

guint64
lattice_app_get_upload_limit(
	LatticeApp *self
);

/* account commands, for a frontend with no room open */
gboolean
lattice_app_is_account_command(
	const gchar *line
);

void
lattice_app_run_account_command_async(
	LatticeApp          *self,
	const gchar         *line,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
lattice_app_run_account_command_finish(
	LatticeApp    *self,
	GAsyncResult  *result,
	GError       **error
);

gchar *
lattice_app_add_room_group(
	LatticeApp   *self,
	const gchar  *name,
	GError      **error
);

gboolean
lattice_app_set_room_group(
	LatticeApp   *self,
	const gchar  *room_id,
	const gchar  *group_id,
	GError      **error
);

gboolean
lattice_app_move_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	gint          delta,
	GError      **error
);

gchar *
lattice_app_rename_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	const gchar  *name,
	GError      **error
);

gboolean
lattice_app_set_room_group_collapsed(
	LatticeApp   *self,
	const gchar  *group_id,
	gboolean      collapsed,
	GError      **error
);

gboolean
lattice_app_remove_room_group(
	LatticeApp   *self,
	const gchar  *group_id,
	GError      **error
);

void
lattice_app_preload(
	LatticeApp *self
);

void
lattice_app_add_demo_previews(
	LatticeApp *self
);

void
lattice_app_open_demo_choices(
	LatticeApp  *self,
	const gchar *room_id
);

void
lattice_app_open_demo_media_picker(
	LatticeApp  *self,
	const gchar *room_id
);

/**
 * LatticeDaemonClient:
 *
 * See lattice-daemon-client.h.
 */
struct _LatticeDaemonClient;

struct _LatticeDaemonClient *
lattice_app_get_daemon_client(
	LatticeApp *self
);

G_END_DECLS

#endif /* LATTICE_APP_H */
