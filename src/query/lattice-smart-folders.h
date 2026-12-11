/* lattice-smart-folders.h - saved queries in the room list, and watches
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_SMART_FOLDERS_H
#define LATTICE_SMART_FOLDERS_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "query/lattice-query-result.h"
#include "core/lattice-app.h"

G_BEGIN_DECLS

/**
 * LATTICE_SMART_FOLDERS_EVENT:
 *
 * The account data type the folders are stored under, so every device of
 * the account shows the same ones.
 */
#define LATTICE_SMART_FOLDERS_EVENT "org.lattice.smart_folders"

/**
 * LATTICE_SMART_FOLDERS_MAX:
 *
 * The most folders an account keeps; more stored ones are skipped.
 */
#define LATTICE_SMART_FOLDERS_MAX (32)

/**
 * LATTICE_SMART_FOLDER_QUERY_MAX:
 *
 * The longest query a folder holds, in bytes.
 */
#define LATTICE_SMART_FOLDER_QUERY_MAX (4096)

/**
 * LATTICE_SMART_FOLDER_NAME_MAX:
 *
 * The longest name a folder has, in characters (one line).
 */
#define LATTICE_SMART_FOLDER_NAME_MAX (64)

/**
 * LATTICE_SMART_FOLDERS_JSON_MAX:
 *
 * The largest stored content read or written, in bytes (a Matrix event
 * is at most 64 KiB).
 */
#define LATTICE_SMART_FOLDERS_JSON_MAX (60000)

/**
 * LATTICE_SMART_FOLDERS_VERSION:
 *
 * The format written; a newer one is not read, nor written over.
 */
#define LATTICE_SMART_FOLDERS_VERSION (1)

/**
 * LATTICE_SMART_FOLDER_WATCH_INTERVAL:
 *
 * Seconds between two runs of one folder's query after a sync (the
 * debounce of watches and unread counts).
 */
#define LATTICE_SMART_FOLDER_WATCH_INTERVAL (30)

/**
 * LATTICE_SMART_FOLDER_WATCH_MAX_SHOWN:
 *
 * The most notifications one folder shows per run; the rest are summed
 * up in one "and N more".
 */
#define LATTICE_SMART_FOLDER_WATCH_MAX_SHOWN (3)

/**
 * LATTICE_SMART_FOLDER_ID_PREFIX:
 *
 * What a folder's row in the room list has before the folder's id, in
 * place of a room id (lattice_room_list_item_get_smart_folder_id()).
 */
#define LATTICE_SMART_FOLDER_ID_PREFIX "folder:"

/* ── LatticeSmartFolder ──────────────────────────────────────────────── */

#define LATTICE_TYPE_SMART_FOLDER (lattice_smart_folder_get_type ())
G_DECLARE_FINAL_TYPE(LatticeSmartFolder, lattice_smart_folder, LATTICE, SMART_FOLDER, GObject)

const gchar *
lattice_smart_folder_get_id(
	LatticeSmartFolder *self
);

const gchar *
lattice_smart_folder_get_name(
	LatticeSmartFolder *self
);

const gchar *
lattice_smart_folder_get_query(
	LatticeSmartFolder *self
);

const gchar *
lattice_smart_folder_get_icon(
	LatticeSmartFolder *self
);

gboolean
lattice_smart_folder_get_watch(
	LatticeSmartFolder *self
);

gboolean
lattice_smart_folder_get_quiet(
	LatticeSmartFolder *self
);

guint
lattice_smart_folder_get_unread(
	LatticeSmartFolder *self
);

gint64
lattice_smart_folder_get_seen(
	LatticeSmartFolder *self
);

/* ── LatticeSmartFolders ─────────────────────────────────────────────── */

#define LATTICE_TYPE_SMART_FOLDERS (lattice_smart_folders_get_type ())
G_DECLARE_FINAL_TYPE(LatticeSmartFolders, lattice_smart_folders, LATTICE, SMART_FOLDERS, GObject)

LatticeSmartFolders *
lattice_app_get_smart_folders(
	LatticeApp *self
);

GListModel *
lattice_smart_folders_get_folders(
	LatticeSmartFolders *self
);

LatticeSmartFolder *
lattice_smart_folders_lookup(
	LatticeSmartFolders *self,
	const gchar         *id
);

LatticeSmartFolder *
lattice_smart_folders_find(
	LatticeSmartFolders *self,
	const gchar         *name_or_id
);

gboolean
lattice_smart_folders_check_query(
	LatticeSmartFolders  *self,
	const gchar          *query,
	GError              **error
);

LatticeSmartFolder *
lattice_smart_folders_add(
	LatticeSmartFolders  *self,
	const gchar          *name,
	const gchar          *query,
	GError              **error
);

gboolean
lattice_smart_folders_rename(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *name,
	GError              **error
);

gboolean
lattice_smart_folders_update(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *query,
	GError              **error
);

gboolean
lattice_smart_folders_set_icon(
	LatticeSmartFolders  *self,
	const gchar          *id,
	const gchar          *icon,
	GError              **error
);

gboolean
lattice_smart_folders_set_watch(
	LatticeSmartFolders  *self,
	const gchar          *id,
	gboolean              enabled,
	gboolean              quiet,
	GError              **error
);

gboolean
lattice_smart_folders_remove(
	LatticeSmartFolders *self,
	const gchar         *id
);

gboolean
lattice_smart_folders_load_json(
	LatticeSmartFolders  *self,
	const gchar          *json,
	GError              **error
);

gchar *
lattice_smart_folders_to_json(
	LatticeSmartFolders *self
);

void
lattice_smart_folders_run_async(
	LatticeSmartFolders *self,
	const gchar         *id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

LatticeQueryResult *
lattice_smart_folders_run_finish(
	LatticeSmartFolders  *self,
	GAsyncResult         *result,
	GError              **error
);

void
lattice_smart_folders_mark_seen(
	LatticeSmartFolders *self,
	const gchar         *id
);

void
lattice_smart_folders_refresh(
	LatticeSmartFolders *self
);

gboolean
lattice_smart_folders_get_busy(
	LatticeSmartFolders *self
);

void
lattice_smart_folders_set_watch_interval(
	LatticeSmartFolders *self,
	guint                seconds
);

G_END_DECLS

#endif /* LATTICE_SMART_FOLDERS_H */
