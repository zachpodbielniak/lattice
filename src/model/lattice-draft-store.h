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
 * Largest draft kept for one room (a Matrix event is at most 64 KiB).
 */
#define LATTICE_DRAFT_MAX_BYTES (64 * 1024)

/**
 * LATTICE_DRAFT_MAX_ROOMS:
 *
 * Most rooms with a draft; beyond it the least recently changed is
 * dropped.
 */
#define LATTICE_DRAFT_MAX_ROOMS (500)

/**
 * LATTICE_DRAFT_MAX_FILE:
 *
 * Largest drafts file read.
 */
#define LATTICE_DRAFT_MAX_FILE (8 * 1024 * 1024)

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
	const gchar       *room_id
);

gboolean
lattice_draft_store_set(
	LatticeDraftStore  *self,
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
