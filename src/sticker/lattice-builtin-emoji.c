/* lattice-builtin-emoji.c - the custom emoji built into lattice
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * data/emoji/builtin/ compiled in: each picture and the mxc:// address
 * the same picture has on a server.  Messages and reactions carry that
 * address, as those of any custom emoji do, so other clients show it and
 * everyone's reaction with one is the same reaction.  lattice itself
 * never asks for the address: lattice_builtin_emoji_get_media() has the
 * picture.
 */

#include "lattice-sticker-private.h"

#include <string.h>

/* the table is megabytes of numbers: nothing for the scanner */
#ifndef __GI_SCANNER__
#include "lattice-builtin-emoji-data.h"
#else
static const struct
{
	const gchar *name;
	const gchar *mxc;
	const gchar *data;
	gsize        length;
} lattice_builtin_emoji[] = { { NULL, NULL, NULL, 0 } };
#endif

#define BUILTIN_PACK_ID "lattice"

static LatticeStickerPack *
make_pack(void)
{
	g_autoptr(LatticeStickerPack) pack = lattice_sticker_pack_new(BUILTIN_PACK_ID, "Built in", NULL);
	guint i;

	g_return_val_if_fail(pack != NULL, NULL);
	lattice_sticker_pack_set_usage(pack, LATTICE_STICKER_USAGE_EMOTICON);
	lattice_sticker_pack_set_source_internal(pack, LATTICE_STICKER_PACK_SOURCE_BUILTIN, NULL, NULL);
	for (i = 0; lattice_builtin_emoji[i].name != NULL; i++)
	{
		g_autoptr(LatticeSticker) sticker = NULL;
		g_autoptr(GBytes) bytes = NULL;
		g_autoptr(GError) error = NULL;
		g_autofree gchar *mimetype = NULL;

		/* on no server yet: nobody else could see it */
		if (lattice_builtin_emoji[i].mxc == NULL)
			continue;
		sticker = lattice_sticker_new(lattice_builtin_emoji[i].name, &error);
		if (sticker == NULL || !lattice_sticker_set_url(sticker, lattice_builtin_emoji[i].mxc, &error))
		{
			g_warning("built-in emoji %s: %s", lattice_builtin_emoji[i].name, error->message);
			continue;
		}
		bytes = g_bytes_new_static(lattice_builtin_emoji[i].data, lattice_builtin_emoji[i].length);
		mimetype = lattice_media_sniff_mimetype(bytes, NULL);
		lattice_sticker_set_info(sticker, mimetype, 0, 0, (gint64)lattice_builtin_emoji[i].length);
		if (!lattice_sticker_pack_add_sticker(pack, sticker, &error))
			g_warning("built-in emoji %s: %s", lattice_builtin_emoji[i].name, error->message);
	}
	return g_list_model_get_n_items(lattice_sticker_pack_get_stickers(pack)) > 0 ? g_steal_pointer(&pack) : NULL;
}

/**
 * lattice_sticker_pack_get_builtin:
 *
 * The custom emoji that come with lattice, which every signed-in account
 * has in every room, after its own and the room's
 * (lattice_account_get_emote_packs()).  Main thread only.
 *
 * Returns: (transfer none) (nullable): the pack
 *   (%LATTICE_STICKER_PACK_SOURCE_BUILTIN), or %NULL when none of its
 *   pictures is on a server yet
 *
 * Since: 0.74.0
 */
LatticeStickerPack *
lattice_sticker_pack_get_builtin(void)
{
	static LatticeStickerPack *pack = NULL;
	static gboolean made = FALSE;

	if (!made)
	{
		pack = make_pack();
		made = TRUE;
	}
	return pack;
}

/*
 * lattice_builtin_emoji_get_media:
 *
 * The picture of the built-in emoji at @mxc_uri, or NULL when that is
 * something else's address.
 */
GBytes *
lattice_builtin_emoji_get_media(
	const gchar *mxc_uri
){
	guint i;

	for (i = 0; mxc_uri != NULL && lattice_builtin_emoji[i].name != NULL; i++)
	{
		if (g_strcmp0(lattice_builtin_emoji[i].mxc, mxc_uri) == 0)
			return g_bytes_new_static(lattice_builtin_emoji[i].data, lattice_builtin_emoji[i].length);
	}
	return NULL;
}
