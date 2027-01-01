/* lattice-sticker-pack.h - a pack of stickers and custom emoji
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_STICKER_PACK_H
#define LATTICE_STICKER_PACK_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>
#include "core/lattice-types.h"
#include "sticker/lattice-sticker.h"

G_BEGIN_DECLS

/**
 * LATTICE_STICKER_EVENT_USER_EMOTES:
 *
 * The MSC2545 account-data type of the user's personal pack.
 */
#define LATTICE_STICKER_EVENT_USER_EMOTES "im.ponies.user_emotes"

/**
 * LATTICE_STICKER_EVENT_ROOM_EMOTES:
 *
 * The MSC2545 state-event type of a room's packs (one per state key).
 */
#define LATTICE_STICKER_EVENT_ROOM_EMOTES "im.ponies.room_emotes"

/**
 * LATTICE_STICKER_EVENT_EMOTE_ROOMS:
 *
 * The MSC2545 account-data type listing rooms whose packs are enabled
 * everywhere.
 */
#define LATTICE_STICKER_EVENT_EMOTE_ROOMS "im.ponies.emote_rooms"

/**
 * LATTICE_STICKER_PACK_MANIFEST:
 *
 * The file name of a local pack's manifest.
 */
#define LATTICE_STICKER_PACK_MANIFEST "pack.yaml"

/**
 * LATTICE_STICKER_PACK_MAX_IMAGES:
 *
 * Most images one pack may hold; more are ignored.
 */
#define LATTICE_STICKER_PACK_MAX_IMAGES (2000)

/**
 * LATTICE_STICKER_PACK_JSON_MAX_BYTES:
 *
 * Largest MSC2545 JSON accepted for one pack.
 */
#define LATTICE_STICKER_PACK_JSON_MAX_BYTES (1024 * 1024)

/**
 * LatticeStickerPackSource:
 * @LATTICE_STICKER_PACK_SOURCE_LOCAL: a pack on disk (a local directory or
 *   an import)
 * @LATTICE_STICKER_PACK_SOURCE_USER: the account's personal pack
 *   (`im.ponies.user_emotes` account data)
 * @LATTICE_STICKER_PACK_SOURCE_ROOM: a room's pack (`im.ponies.room_emotes`
 *   state); lattice_sticker_pack_get_room_id() and
 *   lattice_sticker_pack_get_state_key() say which
 * @LATTICE_STICKER_PACK_SOURCE_BUILTIN: the emoji that come with lattice
 *   (lattice_sticker_pack_get_builtin()); since 0.75.0
 *
 * Where a #LatticeStickerPack comes from.  Values are append-only.
 */
typedef enum
{
	LATTICE_STICKER_PACK_SOURCE_LOCAL,
	LATTICE_STICKER_PACK_SOURCE_USER,
	LATTICE_STICKER_PACK_SOURCE_ROOM,
	LATTICE_STICKER_PACK_SOURCE_BUILTIN
} LatticeStickerPackSource;

GType
lattice_sticker_pack_source_get_type(void) G_GNUC_CONST;
#define LATTICE_TYPE_STICKER_PACK_SOURCE (lattice_sticker_pack_source_get_type ())

#define LATTICE_TYPE_STICKER_PACK (lattice_sticker_pack_get_type ())

G_DECLARE_FINAL_TYPE(LatticeStickerPack, lattice_sticker_pack, LATTICE, STICKER_PACK, GObject)

gboolean
lattice_sticker_pack_validate_id(
	const gchar  *id,
	GError      **error
);

LatticeStickerPack *
lattice_sticker_pack_new(
	const gchar  *id,
	const gchar  *display_name,
	GError      **error
);

LatticeStickerPack *
lattice_sticker_pack_get_builtin(void);

LatticeStickerPack *
lattice_sticker_pack_new_from_dir(
	const gchar  *dir,
	gint64        max_image_bytes,
	GError      **error
);

LatticeStickerPack *
lattice_sticker_pack_new_from_msc2545_json(
	const gchar  *id,
	const gchar  *json,
	GError      **error
);

gchar *
lattice_sticker_pack_to_msc2545_json(
	LatticeStickerPack  *self,
	GError             **error
);

gchar *
lattice_sticker_pack_to_yaml(
	LatticeStickerPack *self
);

const gchar *
lattice_sticker_pack_get_id(
	LatticeStickerPack *self
);

const gchar *
lattice_sticker_pack_get_display_name(
	LatticeStickerPack *self
);

const gchar *
lattice_sticker_pack_get_avatar(
	LatticeStickerPack *self
);

void
lattice_sticker_pack_set_avatar(
	LatticeStickerPack *self,
	const gchar        *avatar
);

const gchar *
lattice_sticker_pack_get_attribution(
	LatticeStickerPack *self
);

LatticeStickerUsage
lattice_sticker_pack_get_usage(
	LatticeStickerPack *self
);

void
lattice_sticker_pack_set_usage(
	LatticeStickerPack  *self,
	LatticeStickerUsage  usage
);

const gchar *
lattice_sticker_pack_get_dir(
	LatticeStickerPack *self
);

GListModel *
lattice_sticker_pack_get_stickers(
	LatticeStickerPack *self
);

LatticeSticker *
lattice_sticker_pack_lookup(
	LatticeStickerPack *self,
	const gchar        *shortcode
);

gboolean
lattice_sticker_pack_add_sticker(
	LatticeStickerPack  *self,
	LatticeSticker      *sticker,
	GError             **error
);

LatticeStickerUsage
lattice_sticker_pack_get_sticker_usage(
	LatticeStickerPack *self,
	LatticeSticker     *sticker
);

gchar **
lattice_sticker_pack_get_warnings(
	LatticeStickerPack *self
);

LatticeStickerPackSource
lattice_sticker_pack_get_source(
	LatticeStickerPack *self
);

const gchar *
lattice_sticker_pack_get_room_id(
	LatticeStickerPack *self
);

const gchar *
lattice_sticker_pack_get_state_key(
	LatticeStickerPack *self
);

G_END_DECLS

#endif /* LATTICE_STICKER_PACK_H */
