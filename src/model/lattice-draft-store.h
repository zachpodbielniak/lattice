/* lattice-draft-store.h - unsent composer text per room
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_DRAFT_STORE_H
#define LATTICE_DRAFT_STORE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_DRAFT_MAX_BYTES:
 *
 * Largest draft kept for one room.  More than can be sent at once (a Matrix
 * event is at most 64 KiB): a text that has to be shortened first, or a
 * pasted log, is not lost either.  #LatticeDraftStore:max-bytes can say less.
 */
#define LATTICE_DRAFT_MAX_BYTES (16 * 1024 * 1024)

/**
 * LATTICE_DRAFT_MAX_ROOMS:
 *
 * Most rooms with a draft; beyond it the least recently changed is
 * dropped.
 */
#define LATTICE_DRAFT_MAX_ROOMS (500)

/**
 * LATTICE_DRAFT_MAX_TOTAL:
 *
 * Longest that all drafts may be together; beyond it the least recently
 * changed is dropped.
 */
#define LATTICE_DRAFT_MAX_TOTAL (64 * 1024 * 1024)

/**
 * LATTICE_DRAFT_MAX_FILE:
 *
 * Largest drafts file read: %LATTICE_DRAFT_MAX_TOTAL of text that is all
 * escapes in YAML, and the rest of the file.
 */
#define LATTICE_DRAFT_MAX_FILE (400 * 1024 * 1024)

#define LATTICE_TYPE_DRAFT_STORE (lattice_draft_store_get_type ())

G_DECLARE_FINAL_TYPE(LatticeDraftStore, lattice_draft_store, LATTICE, DRAFT_STORE, GObject)

gchar *
lattice_draft_store_get_default_path(void);

LatticeDraftStore *
lattice_draft_store_new(
	const gchar *path
);

const gchar *
lattice_draft_store_get_path(
	LatticeDraftStore *self
);

gboolean
lattice_draft_store_load(
	LatticeDraftStore  *self,
	GError            **error
);

void
lattice_draft_store_load_async(
	LatticeDraftStore   *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_draft_store_load_finish(
	LatticeDraftStore  *self,
	GAsyncResult       *result,
	GError            **error
);

gboolean
lattice_draft_store_get_loaded(
	LatticeDraftStore *self
);

void
lattice_draft_store_save_async(
	LatticeDraftStore   *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_draft_store_save_finish(
	LatticeDraftStore  *self,
	GAsyncResult       *result,
	GError            **error
);

void
lattice_draft_store_save_in_background(
	LatticeDraftStore *self
);

gboolean
lattice_draft_store_save(
	LatticeDraftStore  *self,
	GError            **error
);

const gchar *
lattice_draft_store_get(
	LatticeDraftStore *self,
	const gchar       *user_id,
	const gchar       *room_id
);

gboolean
lattice_draft_store_set(
	LatticeDraftStore  *self,
	const gchar        *user_id,
	const gchar        *room_id,
	const gchar        *text,
	GError            **error
);

gchar **
lattice_draft_store_list_rooms(
	LatticeDraftStore *self
);

gboolean
lattice_draft_store_get_dirty(
	LatticeDraftStore *self
);

G_END_DECLS

#endif /* LATTICE_DRAFT_STORE_H */
