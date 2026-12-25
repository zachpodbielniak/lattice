/* lattice-plugin-manager.h - discovery, grants, hooks and commands
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_PLUGIN_MANAGER_H
#define LATTICE_PLUGIN_MANAGER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "plugin/lattice-plugin.h"

G_BEGIN_DECLS

/**
 * LATTICE_PLUGIN_STORAGE_MAX_BYTES:
 *
 * Largest per-plugin storage file (the `storage` capability), in bytes.
 */
#define LATTICE_PLUGIN_STORAGE_MAX_BYTES (256 * 1024)

/**
 * LATTICE_PLUGIN_MAX_SENDS_PER_CALL:
 *
 * How many messages one hook call may send; more are refused, so a
 * buggy plugin cannot flood a room from one event.
 */
#define LATTICE_PLUGIN_MAX_SENDS_PER_CALL (5)

#define LATTICE_TYPE_PLUGIN_MANAGER (lattice_plugin_manager_get_type ())

G_DECLARE_FINAL_TYPE(LatticePluginManager, lattice_plugin_manager, LATTICE, PLUGIN_MANAGER, GObject)

LatticePluginManager *
lattice_plugin_manager_new(
	LatticeConfig *config
);

LatticeConfig *
lattice_plugin_manager_get_config(
	LatticePluginManager *self
);

void
lattice_plugin_manager_set_search_path(
	LatticePluginManager *self,
	const gchar * const  *dirs
);

gchar **
lattice_plugin_manager_get_search_path(
	LatticePluginManager *self
);

void
lattice_plugin_manager_load_all(
	LatticePluginManager *self
);

void
lattice_plugin_manager_load_all_async(
	LatticePluginManager *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lattice_plugin_manager_load_all_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
);

void
lattice_plugin_manager_flush_storage(
	LatticePluginManager *self
);

void
lattice_plugin_manager_flush_storage_async(
	LatticePluginManager *self,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lattice_plugin_manager_flush_storage_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
);

void
lattice_plugin_manager_unload_all(
	LatticePluginManager *self
);

gboolean
lattice_plugin_manager_is_loaded(
	LatticePluginManager *self
);

GListModel *
lattice_plugin_manager_get_plugins(
	LatticePluginManager *self
);

LatticePlugin *
lattice_plugin_manager_lookup(
	LatticePluginManager *self,
	const gchar          *id
);

gchar **
lattice_plugin_manager_get_warnings(
	LatticePluginManager *self
);

void
lattice_plugin_manager_disable(
	LatticePluginManager *self,
	const gchar          *id,
	const gchar          *reason
);

guint
lattice_plugin_manager_dispatch(
	LatticePluginManager *self,
	LatticePluginHook     hook,
	GVariant             *payload
);

gboolean
lattice_plugin_manager_run_before_send(
	LatticePluginManager  *self,
	const gchar           *room_id,
	const gchar           *text,
	gchar                **out_text,
	gchar                **veto_reason
);

gboolean
lattice_plugin_manager_is_command(
	LatticePluginManager *self,
	const gchar          *line
);

gboolean
lattice_plugin_manager_run_command(
	LatticePluginManager  *self,
	const gchar           *room_id,
	const gchar           *line,
	gchar                **output,
	GError               **error
);

gboolean
lattice_plugin_manager_render_widget(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *widget_id,
	const gchar           *instance_id,
	const gchar           *room_id,
	GHashTable            *config,
	gchar                **json,
	GError               **error
);

gboolean
lattice_plugin_manager_run_widget_action(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *widget_id,
	const gchar           *instance_id,
	const gchar           *room_id,
	const gchar           *action_id,
	const gchar           *payload,
	GError               **error
);

gchar **
lattice_plugin_manager_list_commands(
	LatticePluginManager *self
);

const gchar *
lattice_plugin_manager_get_command_description(
	LatticePluginManager *self,
	const gchar          *name
);

const gchar *
lattice_plugin_capability_describe(
	const gchar *capability
);

gchar *
lattice_plugin_describe_consent(
	LatticePlugin       *self,
	const gchar * const *capabilities
);

gboolean
lattice_plugin_manager_is_granted(
	LatticePluginManager *self,
	const gchar          *id,
	const gchar          *capability
);

gboolean
lattice_plugin_manager_set_granted(
	LatticePluginManager  *self,
	const gchar           *id,
	const gchar           *capability,
	gboolean               granted,
	GError               **error
);

gboolean
lattice_plugin_manager_is_enabled(
	LatticePluginManager *self,
	const gchar          *id
);

gboolean
lattice_plugin_manager_set_enabled(
	LatticePluginManager  *self,
	const gchar           *id,
	gboolean               enabled,
	GError               **error
);

gboolean
lattice_plugin_manager_approve(
	LatticePluginManager  *self,
	LatticePlugin         *plugin,
	GError               **error
);

gchar **
lattice_plugin_manager_get_unapproved(
	LatticePluginManager *self,
	LatticePlugin        *plugin
);

gboolean
lattice_plugin_manager_set_setting(
	LatticePluginManager  *self,
	const gchar           *plugin_id,
	const gchar           *key,
	const gchar           *value,
	GError               **error
);

void
lattice_plugin_manager_reload(
	LatticePluginManager *self
);

void
lattice_plugin_manager_set_secret_async(
	LatticePluginManager *self,
	const gchar          *plugin_id,
	const gchar          *key,
	const gchar          *value,
	GCancellable         *cancellable,
	GAsyncReadyCallback   callback,
	gpointer              user_data
);

gboolean
lattice_plugin_manager_set_secret_finish(
	LatticePluginManager  *self,
	GAsyncResult          *result,
	GError               **error
);

G_END_DECLS

#endif /* LATTICE_PLUGIN_MANAGER_H */
