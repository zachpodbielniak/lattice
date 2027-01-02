/* lattice-plugin-private.h - liblattice-internal plugin plumbing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not introspected.  The host API both runtimes expose
 * (lattice.log, lattice.send_message, ...) is implemented once, here, so
 * Lua and Tallow plugins get exactly the same checks: every call that
 * reaches outside the sandbox goes through one of these functions, and
 * each one checks the plugin's grants first.
 */

#ifndef LATTICE_PLUGIN_PRIVATE_H
#define LATTICE_PLUGIN_PRIVATE_H

#include "lattice.h"
#include <json-glib/json-glib.h>

G_BEGIN_DECLS

/* the limits of host API arguments; longer input is refused */
#define LATTICE_PLUGIN_LOG_MAX          (1024)
#define LATTICE_PLUGIN_TEXT_MAX         (64 * 1024)
#define LATTICE_PLUGIN_KEY_MAX          (256)
#define LATTICE_PLUGIN_COMMAND_NAME_MAX (32)
#define LATTICE_PLUGIN_DESCRIPTION_MAX  (256)
#define LATTICE_PLUGIN_ROOM_ID_MAX      (255)
/* what one plugin may register */
#define LATTICE_PLUGIN_MAX_COMMANDS     (64)
/* what one call may queue besides messages: lattice.show, notify,
 * widget_update and media_picker_open.  Enough for every widget of a full
 * board; the copies wait in lattice's memory until the call returns */
#define LATTICE_PLUGIN_MAX_EFFECTS_PER_CALL      (128)
#define LATTICE_PLUGIN_MAX_EFFECT_BYTES_PER_CALL (4 * 1024 * 1024)

/* ── LatticePlugin internals (lattice-plugin.c) ─────────────────────── */

G_GNUC_INTERNAL void
lattice_plugin_set_state(
	LatticePlugin      *self,
	LatticePluginState  state,
	const gchar        *reason
);

G_GNUC_INTERNAL void
lattice_plugin_set_granted(
	LatticePlugin       *self,
	const gchar * const *granted
);

G_GNUC_INTERNAL void
lattice_plugin_set_manager(
	LatticePlugin        *self,
	LatticePluginManager *manager
);

G_GNUC_INTERNAL LatticePluginManager *
lattice_plugin_get_manager(
	LatticePlugin *self
);

G_GNUC_INTERNAL void
lattice_plugin_set_setting_internal(
	LatticePlugin *self,
	const gchar   *key,
	const gchar   *value
);

G_GNUC_INTERNAL void
lattice_plugin_clear_settings_internal(
	LatticePlugin *self
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_setting(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
);

G_GNUC_INTERNAL void
lattice_plugin_set_storage_internal(
	LatticePlugin *self,
	JsonObject    *store,
	const GError  *error
);

G_GNUC_INTERNAL JsonObject *
lattice_plugin_get_storage_internal(
	LatticePlugin  *self,
	GError        **error
);

G_GNUC_INTERNAL void
lattice_plugin_set_runtime_object(
	LatticePlugin        *self,
	LatticePluginRuntime *runtime
);

G_GNUC_INTERNAL LatticePluginRuntime *
lattice_plugin_get_runtime_object(
	LatticePlugin *self
);

G_GNUC_INTERNAL void
lattice_plugin_add_command(
	LatticePlugin *self,
	const gchar   *name
);

G_GNUC_INTERNAL guint
lattice_plugin_get_n_commands(
	LatticePlugin *self
);

G_GNUC_INTERNAL void
lattice_plugin_clear_commands(
	LatticePlugin *self
);

/*
 * Per-call context: set by the manager around each runtime call and read
 * by the host functions.  `registering` is TRUE only while the plugin's
 * registration runs; `hook` is the hook being called (or -1).
 */
G_GNUC_INTERNAL void
lattice_plugin_begin_call(
	LatticePlugin *self,
	gint           hook,
	gboolean       registering
);

G_GNUC_INTERNAL void
lattice_plugin_end_call(
	LatticePlugin *self
);

G_GNUC_INTERNAL gboolean
lattice_plugin_take_veto(
	LatticePlugin  *self,
	gchar         **reason
);

G_GNUC_INTERNAL gboolean
lattice_plugin_is_registering(
	LatticePlugin *self
);

G_GNUC_INTERNAL gint
lattice_plugin_get_call_hook(
	LatticePlugin *self
);

G_GNUC_INTERNAL gboolean
lattice_plugin_count_send(
	LatticePlugin *self
);

G_GNUC_INTERNAL gboolean
lattice_plugin_count_effect(
	LatticePlugin *self,
	gsize          bytes
);

G_GNUC_INTERNAL void
lattice_plugin_set_veto(
	LatticePlugin *self,
	const gchar   *reason
);

/* ── the host API (lattice-plugin-host.c) ───────────────────────────── */

G_GNUC_INTERNAL void
lattice_plugin_host_log(
	LatticePlugin *plugin,
	const gchar   *message
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_register_command(
	LatticePlugin  *plugin,
	const gchar    *name,
	const gchar    *description,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_send_message(
	LatticePlugin  *plugin,
	const gchar    *room_id,
	const gchar    *text,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_notify(
	LatticePlugin  *plugin,
	const gchar    *title,
	const gchar    *body,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_show(
	LatticePlugin  *plugin,
	const gchar    *title,
	const gchar    *text,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_json_get(
	LatticePlugin  *plugin,
	const gchar    *text,
	const gchar    *path,
	gchar         **value,
	GError        **error
);

G_GNUC_INTERNAL gint64
lattice_plugin_host_json_count(
	LatticePlugin *plugin,
	const gchar   *text,
	const gchar   *path
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_local_time(
	LatticePlugin *plugin
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_uri_escape(
	LatticePlugin *plugin,
	const gchar   *text
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_storage_get(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_storage_set(
	LatticePlugin  *plugin,
	const gchar    *key,
	const gchar    *value,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_config_get(
	LatticePlugin  *plugin,
	const gchar    *key,
	gchar         **value,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_veto(
	LatticePlugin  *plugin,
	const gchar    *reason,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_set_timer(
	LatticePlugin  *plugin,
	const gchar    *name,
	gint64          seconds,
	gboolean        repeat,
	GError        **error
);

G_GNUC_INTERNAL void
lattice_plugin_host_cancel_timer(
	LatticePlugin *plugin,
	const gchar   *name
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_http_get(
	LatticePlugin  *plugin,
	const gchar    *url,
	GError        **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_http_post(
	LatticePlugin  *plugin,
	const gchar    *url,
	const gchar    *body,
	const gchar    *content_type,
	GError        **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_file(
	LatticePlugin  *plugin,
	const gchar    *op,
	const gchar    *path,
	const gchar    *text,
	GError        **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_media_picker_open(
	LatticePlugin  *plugin,
	const gchar    *title,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_media_picker_group(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_media_picker_add(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *title,
	const gchar    *preview_url,
	const gchar    *url,
	gint64          width,
	gint64          height,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_media_picker_done(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *status,
	const gchar    *next,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_media_picker_is_open(
	LatticePlugin *plugin,
	const gchar   *id
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_choice_add(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *group,
	const gchar    *token,
	const gchar    *title,
	const gchar    *note,
	const gchar    *detail,
	const gchar    *preview_url,
	const gchar    *actions,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_choice_update(
	LatticePlugin  *plugin,
	const gchar    *id,
	const gchar    *token,
	const gchar    *note,
	const gchar    *actions,
	GError        **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_host_widget_update(
	LatticePlugin  *plugin,
	const gchar    *instance_id,
	const gchar    *json,
	GError        **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_feed_parse(
	LatticePlugin  *plugin,
	const gchar    *text,
	GError        **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_host_storage_path(
	LatticePlugin *plugin
);

G_GNUC_INTERNAL JsonObject *
lattice_plugin_host_storage_load(
	LatticePluginManager  *manager,
	LatticePlugin         *plugin,
	GError               **error
);

/* ── scoped capabilities (lattice-plugin.c) ──────────────────────────── */

/* the most files: or network: entries a manifest may declare */
#define LATTICE_PLUGIN_MAX_SCOPES (16)

/*
 * LatticePluginFileScope:
 * One files: entry: an absolute, normalized path (not yet resolved:
 * symlinks are resolved when a plugin uses it, off the main loop) and
 * whether it may be written.
 */
typedef struct
{
	gchar    *path;
	gboolean  write;
} LatticePluginFileScope;

G_GNUC_INTERNAL gchar *
lattice_plugin_normalize_path_internal(
	const gchar  *path,
	GError      **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_origin_from_url(
	const gchar *url,
	gboolean     bare
);

G_GNUC_INTERNAL GPtrArray *
lattice_plugin_get_file_scopes_internal(
	LatticePlugin *self
);

G_GNUC_INTERNAL gboolean
lattice_plugin_network_allows_internal(
	LatticePlugin *self,
	const gchar   *url
);

/* ── manager internals (lattice-plugin-manager.c) ───────────────────── */

/* the most timers one plugin may hold */
#define LATTICE_PLUGIN_MAX_TIMERS (16)
/* lattice.http_get: requests in flight per plugin, body bytes kept */
#define LATTICE_PLUGIN_HTTP_MAX_INFLIGHT (4)
/* and those that wait for one of them to end: a dashboard full of one
 * plugin's widgets asks for all of them at once */
#define LATTICE_PLUGIN_HTTP_MAX_WAITING (32)
#define LATTICE_PLUGIN_HTTP_MAX_BYTES (64 * 1024)

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_set_timer_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *name,
	gint64                 seconds,
	gboolean               repeat,
	GError               **error
);

G_GNUC_INTERNAL void
lattice_plugin_manager_cancel_timer_internal(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *name
);

/* the room of the /command running now (media pickers open there only) */
G_GNUC_INTERNAL void
lattice_plugin_set_call_room_internal(
	LatticePlugin *self,
	const gchar   *room_id
);

G_GNUC_INTERNAL const gchar *
lattice_plugin_get_call_room_internal(
	LatticePlugin *self
);

/* media pickers (lattice-media-picker.c): opened, filled and asked for
 * more through the manager, which checks every URL against the plugin's
 * network scope and fetches the bytes */
G_GNUC_INTERNAL gchar *
lattice_plugin_manager_picker_open_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_picker_group_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_picker_add_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *title,
	const gchar           *preview_url,
	const gchar           *url,
	gint64                 width,
	gint64                 height,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_picker_done_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *status,
	const gchar           *next,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_picker_is_open_internal(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *id
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_choice_add_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *group,
	const gchar           *token,
	const gchar           *title,
	const gchar           *note,
	const gchar           *detail,
	const gchar           *preview_url,
	const gchar           *actions,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_choice_update_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *id,
	const gchar           *token,
	const gchar           *note,
	const gchar           *actions,
	GError               **error
);

G_GNUC_INTERNAL void
lattice_plugin_manager_picker_act_internal(
	LatticePluginManager *self,
	LatticeMediaPicker   *picker,
	const gchar          *group,
	const gchar          *token,
	const gchar          *action
);

G_GNUC_INTERNAL void
lattice_plugin_manager_picker_more_internal(
	LatticePluginManager *self,
	LatticeMediaPicker   *picker,
	const gchar          *group,
	const gchar          *token
);

G_GNUC_INTERNAL void
lattice_plugin_manager_fetch_media_async_internal(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	const gchar          *url,
	gsize                 max_bytes,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

G_GNUC_INTERNAL GBytes *
lattice_plugin_manager_fetch_media_finish_internal(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
);

/* lattice.widget_update(): a widget's data later, emitted after the call */
G_GNUC_INTERNAL gboolean
lattice_plugin_manager_emit_widget_update_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *instance_id,
	const gchar           *json,
	GError               **error
);

G_GNUC_INTERNAL gchar *
lattice_plugin_manager_http_request_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *method,
	const gchar           *url,
	const gchar           *body,
	const gchar           *content_type,
	GError               **error
);

/* lattice.file_*(): bytes read or written, calls in flight per plugin,
 * names a listing returns */
#define LATTICE_PLUGIN_FILE_MAX_BYTES (1024 * 1024)
#define LATTICE_PLUGIN_FILE_MAX_INFLIGHT (4)
#define LATTICE_PLUGIN_FILE_MAX_ENTRIES (1000)

/*
 * Plugin storage files go through the manager's storage thread: writes are
 * queued (the latest text per file wins) and written in order off the main
 * loop; a read sees queued text first, so it never returns a stale file.
 */
G_GNUC_INTERNAL gboolean
lattice_plugin_manager_storage_read_internal(
	LatticePluginManager  *self,
	const gchar           *path,
	gchar                **text,
	gsize                 *len,
	GError               **error
);

G_GNUC_INTERNAL void
lattice_plugin_manager_storage_write_internal(
	LatticePluginManager *self,
	const gchar          *path,
	gchar                *text,
	gsize                 len,
	const gchar          *key,
	const gchar          *value
);

G_GNUC_INTERNAL gchar *
lattice_plugin_manager_file_internal(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *op,
	const gchar           *path,
	const gchar           *text,
	GError               **error
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_add_command(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *name,
	const gchar           *description,
	GError               **error
);

G_GNUC_INTERNAL void
lattice_plugin_manager_emit_send_message(
	LatticePluginManager *self,
	LatticePlugin        *plugin,
	const gchar          *room_id,
	const gchar          *text
);

G_GNUC_INTERNAL gboolean
lattice_plugin_manager_emit_notify(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	const gchar           *body,
	GError               **error
);

/* ── shared helpers ─────────────────────────────────────────────────── */

G_GNUC_INTERNAL gchar *
lattice_plugin_sanitize_text(
	const gchar *text,
	gsize        max_bytes
);

gboolean
lattice_plugin_host_is_loopback(
	const gchar *host
);

gchar *
lattice_plugin_get_secret_owner_internal(
	LatticePlugin *self,
	const gchar   *key
);

const gchar *
lattice_plugin_secret_for_url_internal(
	LatticePlugin  *self,
	const gchar    *url,
	const gchar   **header,
	const gchar   **scheme,
	const gchar   **as
);

/* where secret settings are kept: the account manager's store (a
 * MatrixSecretStore), or NULL while it is locked */
typedef GObject *(*LatticePluginSecretStoreFunc)(gpointer user_data);

void
lattice_plugin_manager_set_secret_store_func_internal(
	LatticePluginManager          *self,
	LatticePluginSecretStoreFunc   func,
	gpointer                       user_data
);

gchar **
lattice_plugin_get_secrets_for_internal(
	LatticePlugin *self,
	const gchar   *origin_key
);

gboolean
lattice_plugin_manager_emit_show(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	const gchar           *title,
	const gchar           *text,
	GError               **error
);

const gchar * const *
lattice_plugin_get_modules_internal(
	LatticePlugin *self
);

gchar *
lattice_plugin_data_dir_internal(
	const gchar *name
);

G_END_DECLS

#endif /* LATTICE_PLUGIN_PRIVATE_H */
