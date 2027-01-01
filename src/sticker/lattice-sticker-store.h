/* lattice-sticker-store.h - every sticker pack lattice knows, and search
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_STICKER_STORE_H
#define LATTICE_STICKER_STORE_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "sticker/lattice-sticker.h"
#include "sticker/lattice-sticker-pack.h"

G_BEGIN_DECLS

#define LATTICE_TYPE_STICKER_STORE (lattice_sticker_store_get_type ())

G_DECLARE_FINAL_TYPE(LatticeStickerStore, lattice_sticker_store, LATTICE, STICKER_STORE, GObject)

LatticeStickerStore *
lattice_sticker_store_new(
	LatticeConfig *config
);

gint64
lattice_sticker_store_get_max_image_bytes(
	LatticeStickerStore *self
);

gchar *
lattice_sticker_store_get_user_dir(
	LatticeStickerStore *self
);

void
lattice_sticker_store_set_user_dir(
	LatticeStickerStore *self,
	const gchar         *dir
);

gchar **
lattice_sticker_store_get_search_path(
	LatticeStickerStore *self
);

void
lattice_sticker_store_load(
	LatticeStickerStore *self
);

gboolean
lattice_sticker_store_is_loaded(
	LatticeStickerStore *self
);

void
lattice_sticker_store_load_async(
	LatticeStickerStore *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_sticker_store_load_finish(
	LatticeStickerStore  *self,
	GAsyncResult         *result,
	GError              **error
);

gboolean
lattice_sticker_store_is_loading(
	LatticeStickerStore *self
);

gchar **
lattice_sticker_store_get_warnings(
	LatticeStickerStore *self
);

GListModel *
lattice_sticker_store_get_packs(
	LatticeStickerStore *self
);

LatticeStickerPack *
lattice_sticker_store_lookup_pack(
	LatticeStickerStore *self,
	const gchar         *id
);

gboolean
lattice_sticker_store_add_pack(
	LatticeStickerStore  *self,
	LatticeStickerPack   *pack,
	GError              **error
);

gboolean
lattice_sticker_store_remove_pack(
	LatticeStickerStore *self,
	const gchar         *id
);

gboolean
lattice_sticker_store_can_import_zip(void);

LatticeStickerPack *
lattice_sticker_store_import(
	LatticeStickerStore  *self,
	const gchar          *source,
	const gchar          *pack_id,
	GError              **error
);

GListModel *
lattice_sticker_store_search(
	LatticeStickerStore *self,
	const gchar         *query,
	LatticeStickerUsage  usage,
	guint                limit
);

GListModel *
lattice_sticker_packs_search(
	GListModel          *packs,
	const gchar         *query,
	LatticeStickerUsage  usage,
	guint                limit
);

LatticeSticker *
lattice_sticker_packs_find_emoticon(
	GListModel  *packs,
	const gchar *shortcode
);

LatticeSticker *
lattice_sticker_packs_find_image(
	GListModel  *packs,
	const gchar *url
);

LatticeSticker *
lattice_sticker_packs_next_emoticon(
	GListModel  *packs,
	const gchar *text,
	gsize        from,
	gsize       *start,
	gsize       *end
);

gchar *
lattice_sticker_packs_render_emoticons(
	GListModel  *packs,
	const gchar *body,
	const gchar *formatted
);

G_END_DECLS

#endif /* LATTICE_STICKER_STORE_H */
