/* lattice-account-private.h - the account layer's internal entry points
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Only liblattice includes this: it names matrix-glib types, which never
 * appear in a public header (clients/ cannot see matrix-glib).
 */

#ifndef LATTICE_ACCOUNT_PRIVATE_H
#define LATTICE_ACCOUNT_PRIVATE_H

#ifndef LATTICE_COMPILATION
#error "lattice-account-private.h is internal to liblattice."
#endif

#include "lattice.h"
#include "matrix-glib.h"

G_BEGIN_DECLS

/* The secret names lattice adds next to matrix-glib's own ("session",
 * "media-cache-key"), all keyed by the account's user id. */
#define LATTICE_SECRET_STORE_KEY "lattice.store-key"
/* the base URL of the homeserver the account's store came from */
#define LATTICE_SECRET_HOMESERVER "lattice.homeserver"

/* ── LatticeHomeserver ───────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeHomeserver *
lattice_homeserver_new_internal(
	const gchar         *base_url,
	const gchar         *server_name,
	const gchar * const *flows,
	gboolean             oidc,
	const gchar         *account_management_uri,
	GListModel          *idps
);

G_GNUC_INTERNAL void
lattice_homeserver_set_qr_login_internal(
	LatticeHomeserver *self,
	gboolean           supported
);

G_GNUC_INTERNAL GListModel *
lattice_identity_providers_from_matrix_internal(
	GListModel *idps
);

/* ── LatticeAccountManager ───────────────────────────────────────────── */

G_GNUC_INTERNAL MatrixSecretStore *
lattice_account_manager_get_secret_store_internal(
	LatticeAccountManager *self
);

/* whether @config's secret store is the start-up passphrase: on macOS,
 * which has no Secret Service, `libsecret` means `passphrase` too */
G_GNUC_INTERNAL gboolean
lattice_secret_backend_is_passphrase_internal(
	LatticeConfig *config
);

/* the file of the passphrase sealed with the system's key */
G_GNUC_INTERNAL GBytes *
lattice_system_key_file_new_internal(
	GBytes   *sealed,
	gboolean  only
);

G_GNUC_INTERNAL GBytes *
lattice_system_key_file_read_internal(
	const gchar *path,
	gboolean    *only
);

/* the passphrase, from the system's key once more: the app lock */
G_GNUC_INTERNAL void
lattice_account_manager_reveal_async_internal(
	LatticeAccountManager *self,
	GCancellable          *cancellable,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

G_GNUC_INTERNAL gchar *
lattice_account_manager_reveal_finish_internal(
	LatticeAccountManager  *self,
	GAsyncResult           *result,
	GError                **error
);

/* opens the store when that needs no passphrase (the keyring backend) */
G_GNUC_INTERNAL MatrixSecretStore *
lattice_account_manager_open_secret_store_internal(
	LatticeAccountManager *self
);

/* the app lock: notifications carry nothing while it is closed */
G_GNUC_INTERNAL void
lattice_account_manager_set_content_locked_internal(
	LatticeAccountManager *self,
	gboolean               locked
);

G_GNUC_INTERNAL gboolean
lattice_account_manager_get_content_locked_internal(
	LatticeAccountManager *self
);

/* the start-up passphrase's salted PBKDF2 verifier (memory only), or NULL */
G_GNUC_INTERNAL const gchar *
lattice_account_manager_get_passphrase_verifier_internal(
	LatticeAccountManager *self
);

/* matrix.proxy and matrix.request_timeout onto a transport: an invalid
 * proxy fails (the caller must not connect), an empty one means the
 * system's proxy settings. */
G_GNUC_INTERNAL gboolean
lattice_transport_configure_internal(
	MatrixHttp    *http,
	LatticeConfig *config,
	GError       **error
);

G_GNUC_INTERNAL void
lattice_account_manager_load_oidc_clients_async_internal(
	LatticeAccountManager *self,
	GAsyncReadyCallback    callback,
	gpointer               user_data
);

G_GNUC_INTERNAL const gchar *
lattice_account_manager_get_oidc_client_internal(
	LatticeAccountManager *self,
	const gchar           *issuer
);

G_GNUC_INTERNAL void
lattice_account_manager_remember_oidc_client_internal(
	LatticeAccountManager *self,
	const gchar           *issuer,
	const gchar           *client_id
);

G_GNUC_INTERNAL LatticeSecretPrompt *
lattice_account_manager_get_secret_prompt_internal(
	LatticeAccountManager *self
);

G_GNUC_INTERNAL LatticePluginManager *
lattice_account_manager_get_plugins_internal(
	LatticeAccountManager *self
);

/* the app's drafts, which go with an account deleted here */
G_GNUC_INTERNAL void
lattice_account_manager_set_drafts_internal(
	LatticeAccountManager *self,
	LatticeDraftStore     *drafts
);

/* Deletes the drafts of @rooms, but for those another account is in too;
 * without another account, every draft. */
G_GNUC_INTERNAL void
lattice_account_manager_forget_drafts_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account,
	const gchar * const   *rooms
);

/* the rooms with messages of an earlier run (LatticeHeldRoom), counted */
G_GNUC_INTERNAL void
lattice_account_set_held_internal(
	LatticeAccount *self,
	GPtrArray      *rooms
);

G_GNUC_INTERNAL void
lattice_account_manager_account_signed_in_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account
);

G_GNUC_INTERNAL void
lattice_account_manager_account_signed_out_internal(
	LatticeAccountManager *self,
	LatticeAccount        *account
);

G_GNUC_INTERNAL gchar *
lattice_account_manager_account_dir_internal(
	LatticeAccountManager *self,
	const gchar           *user_id
);

G_GNUC_INTERNAL gchar *
lattice_account_hash_user_id(
	const gchar *user_id
);

/* ── LatticeAccount ──────────────────────────────────────────────────── */

G_GNUC_INTERNAL LatticeAccount *
lattice_account_new_internal(
	LatticeAccountManager *manager,
	const gchar           *homeserver,
	const gchar           *user_id
);

G_GNUC_INTERNAL void
lattice_account_index_room_async_internal(
	LatticeAccount      *self,
	const gchar         *room_id,
	guint                backfill_days,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gint64
lattice_account_index_room_finish_internal(
	LatticeAccount *self,
	GAsyncResult   *result,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_account_get_search_indexing_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL guint
lattice_account_index_loaded_internal(
	LatticeAccount *self,
	const gchar    *room_id
);

G_GNUC_INTERNAL void
lattice_account_open_offline_async_internal(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gboolean
lattice_account_open_offline_finish_internal(
	LatticeAccount *self,
	GAsyncResult   *result,
	GError        **error
);

G_GNUC_INTERNAL MatrixClient *
lattice_account_get_client_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL MatrixCryptoMachine *
lattice_account_get_crypto_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL LatticeAccountManager *
lattice_account_get_manager_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL void
lattice_account_emit_typing_changed_internal(
	LatticeAccount *self,
	const gchar    *room_id
);

G_GNUC_INTERNAL void
lattice_account_emit_incoming_call_internal(
	LatticeAccount *self,
	LatticeCall    *call
);

G_GNUC_INTERNAL void
lattice_account_emit_room_joined_internal(
	LatticeAccount *self,
	const gchar    *room_id
);

/* On whose behalf the account works right now (a client's connection), so
 * that what it did can be told to that one alone; NULL when nobody asked. */
G_GNUC_INTERNAL void
lattice_account_set_asker_internal(
	LatticeAccount *self,
	GObject        *asker
);

G_GNUC_INTERNAL GObject *
lattice_account_get_asker_internal(
	LatticeAccount *self
);

/*
 * Whether the list of rooms is all there is: the store was read, or the
 * account is signed out.  While a passphrase is waited for, the keyring is
 * locked or a large store is being read it is not, and an empty list means
 * nothing.  @func hears when it turns TRUE without ::rooms-changed.
 */
typedef void (*LatticeAccountRoomsKnown)(LatticeAccount *account, gpointer user_data);

G_GNUC_INTERNAL gboolean
lattice_account_get_rooms_known_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL void
lattice_account_set_rooms_known_func_internal(
	LatticeAccount           *self,
	LatticeAccountRoomsKnown  func,
	gpointer                  user_data
);

/* Whether there is older history of the room, or of thread @root_id
 * (nullable), also while a page of it is on its way: unlike
 * lattice_account_can_load_older(). */
G_GNUC_INTERNAL gboolean
lattice_account_has_older_internal(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *root_id
);

/* lattice_account_load_older_thread(), and when the page is there (or it
 * turned out that there is none).  Not for a client of the daemon. */
G_GNUC_INTERNAL void
lattice_account_load_older_thread_async_internal(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *root_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gboolean
lattice_account_load_older_thread_finish_internal(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

G_GNUC_INTERNAL void
lattice_account_login_session_internal(
	LatticeAccount      *self,
	const MatrixSession *session,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL struct _LatticeMatrixBridge *
lattice_account_get_bridge_internal(
	LatticeAccount *self
);

/* lattice-account-emotes.c: image packs and the upload limit */
G_GNUC_INTERNAL void
lattice_account_emotes_adopt_internal(
	LatticeAccount *account
);

G_GNUC_INTERNAL void
lattice_account_emotes_release_internal(
	LatticeAccount *account
);

G_GNUC_INTERNAL void
lattice_account_emotes_attach_internal(
	LatticeAccount        *account,
	LatticeChatController *controller
);

G_GNUC_INTERNAL MatrixSyncMode
lattice_account_sync_mode_internal(
	const gchar *mode
);

G_GNUC_INTERNAL void
lattice_account_emit_emoji_progress_internal(
	LatticeAccount *self,
	guint           done,
	guint           total
);

G_GNUC_INTERNAL void
lattice_account_report_internal(
	LatticeAccount *self,
	const gchar    *message
);

G_GNUC_INTERNAL void
lattice_account_apply_config_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL void
lattice_account_upload_file_async(
	LatticeAccount      *self,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

G_GNUC_INTERNAL gchar *
lattice_account_upload_file_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

/* ── LatticeRoom / LatticePublicRoom ─────────────────────────────────── */

G_GNUC_INTERNAL LatticeRoom *
lattice_room_new_internal(
	LatticeAccount *account,
	MatrixRoom     *room,
	GListModel     *members
);

G_GNUC_INTERNAL LatticeRoom *
lattice_room_new_offline_internal(
	const gchar      *room_id,
	const gchar      *name,
	const gchar      *alias,
	const gchar      *topic,
	LatticeRoomFlags  flags,
	GListModel       *members
);

G_GNUC_INTERNAL gboolean
lattice_moderation_room_command_internal(
	LatticeAccount *account,
	const gchar    *room_id,
	const gchar    *command,
	const gchar    *argument
);

G_GNUC_INTERNAL MatrixRoom *
lattice_room_get_matrix_room_internal(
	LatticeRoom *self
);

G_GNUC_INTERNAL LatticeAccount *
lattice_room_get_account_internal(
	LatticeRoom *self
);

G_GNUC_INTERNAL void
lattice_room_set_offline_source_internal(
	LatticeRoom          *self,
	LatticeTimelineModel *timeline,
	LatticeDemoSource    *demo
);

G_GNUC_INTERNAL LatticeTimelineModel *
lattice_room_get_offline_timeline_internal(
	LatticeRoom *self
);

G_GNUC_INTERNAL LatticeDemoSource *
lattice_room_get_offline_demo_internal(
	LatticeRoom *self
);

G_GNUC_INTERNAL LatticePublicRoom *
lattice_public_room_new_from_json_internal(
	JsonObject *chunk
);

G_GNUC_INTERNAL LatticeMembership
lattice_membership_from_matrix(
	MatrixMembership membership
);

/* ── the loopback redirect listener (SSO and OIDC) ───────────────────── */

typedef struct _LatticeLoopback LatticeLoopback;

/*
 * LatticeLoopbackCheck:
 *
 * Validates one redirect (the full URL it arrived on).  Returns TRUE to
 * accept it (the listener completes and closes), FALSE to answer 400 and
 * keep waiting.
 */
typedef gboolean (*LatticeLoopbackCheck)(const gchar *url, gpointer user_data);

G_GNUC_INTERNAL LatticeLoopback *
lattice_loopback_new(
	const gchar  *path,
	GError      **error
);

G_GNUC_INTERNAL const gchar *
lattice_loopback_get_redirect_uri(
	LatticeLoopback *self
);

G_GNUC_INTERNAL void
lattice_loopback_wait_async(
	LatticeLoopback      *self,
	guint                 timeout_s,
	LatticeLoopbackCheck  check,
	gpointer              check_data,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

G_GNUC_INTERNAL gchar *
lattice_loopback_wait_finish(
	LatticeLoopback  *self,
	GAsyncResult     *result,
	GError          **error
);

G_GNUC_INTERNAL void
lattice_loopback_free(
	LatticeLoopback *self
);

G_DEFINE_AUTOPTR_CLEANUP_FUNC(LatticeLoopback, lattice_loopback_free)

/* The first-sync status line (LatticeAccount:sync-status), or NULL. */
G_GNUC_INTERNAL gchar *
lattice_account_sync_status_label_internal(
	gboolean        loading,
	MatrixSyncStage stage,
	guint           loaded,
	guint           total
);

/* AI triage (lattice-ai-triage.c): the message's text, never shown, and the verdict */
void        lattice_notification_set_mark_internal(LatticeNotification *self, const gchar *mark);

G_GNUC_INTERNAL void
lattice_account_manager_take_verifier_internal(
	LatticeAccountManager *self,
	const gchar           *verifier,
	gboolean               given
);

/* ── a client of the daemon ──────────────────────────────────────────── */

G_GNUC_INTERNAL gboolean
lattice_account_get_remote_email_pending_internal(
	LatticeAccount *self
);

G_GNUC_INTERNAL void
lattice_account_set_remote_email_pending_internal(
	LatticeAccount *self,
	gboolean        pending
);

G_GNUC_INTERNAL gchar **
lattice_account_dup_remote_ignored_internal(
	LatticeAccount *self
);

/* The timeline of @room_id when something has asked for it before, else NULL:
 * lattice_account_get_timeline() builds it, or opens it on the daemon. */
G_GNUC_INTERNAL LatticeTimelineModel *
lattice_account_peek_timeline_internal(
	LatticeAccount *self,
	const gchar    *room_id
);

/* The packs @room_id itself has (LatticeStickerPack), whatever the settings
 * show in the pickers. */
G_GNUC_INTERNAL GPtrArray *
lattice_account_list_room_packs_internal(
	LatticeAccount *account,
	const gchar    *room_id
);

/* The packs of @room_id ("": the account's own) as emotes.open answers. */
G_GNUC_INTERNAL JsonObject *
lattice_account_emotes_describe_internal(
	LatticeAccount *account,
	const gchar    *room_id
);

G_GNUC_INTERNAL void
lattice_account_emotes_remote_changed_internal(
	LatticeAccount *account,
	JsonObject     *params
);

G_GNUC_INTERNAL void
lattice_account_emotes_reopen_remote_internal(
	LatticeAccount *account
);

/* A pack a client wants published (emotes.publish). */
G_GNUC_INTERNAL LatticeStickerPack *
lattice_account_emotes_read_pack_internal(
	const gchar  *text,
	GError      **error
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_PRIVATE_H */
