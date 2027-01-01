/* lattice-sticker-private.h - liblattice-internal sticker plumbing
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Not installed and not introspected.
 */

#ifndef LATTICE_STICKER_PRIVATE_H
#define LATTICE_STICKER_PRIVATE_H

#include "lattice.h"

G_BEGIN_DECLS

G_GNUC_INTERNAL void
lattice_sticker_set_pack_id(
	LatticeSticker *self,
	const gchar    *pack_id
);

G_GNUC_INTERNAL gchar *
lattice_sticker_yaml_quote(
	const gchar *text
);

G_GNUC_INTERNAL LatticeStickerPack *
lattice_sticker_pack_load_dir(
	const gchar  *dir,
	const gchar  *id,
	gint64        max_image_bytes,
	GError      **error
);

G_GNUC_INTERNAL void
lattice_sticker_pack_set_source_internal(
	LatticeStickerPack       *self,
	LatticeStickerPackSource  source,
	const gchar              *room_id,
	const gchar              *state_key
);

G_GNUC_INTERNAL GBytes *
lattice_builtin_emoji_get_media(
	const gchar *mxc_uri
);

G_END_DECLS

#endif /* LATTICE_STICKER_PRIVATE_H */
