/* lattice-account-emotes.h - an account's emote and sticker packs, and its upload limit
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_ACCOUNT_EMOTES_H
#define LATTICE_ACCOUNT_EMOTES_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_ACCOUNT_MAX_NEW_EMOJI:
 *
 * How many pictures lattice_account_add_emojis_async() takes at once.
 *
 * Since: 0.67.0
 */
#define LATTICE_ACCOUNT_MAX_NEW_EMOJI (50)

guint64
lattice_account_get_upload_limit(
	LatticeAccount *self
);

GListModel *
lattice_account_get_emote_packs(
	LatticeAccount *self,
	const gchar    *room_id
);

gboolean
lattice_account_get_emote_room_enabled(
	LatticeAccount *self,
	const gchar    *room_id,
	const gchar    *state_key
);

gboolean
lattice_account_can_publish_room_pack(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_publish_sticker_pack_async(
	LatticeAccount      *self,
	LatticeStickerPack  *pack,
	const gchar         *room_id,
	const gchar         *state_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_publish_sticker_pack_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_delete_room_pack_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

GListModel *
lattice_account_list_own_emoji(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_add_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *shortcode,
	const gchar         *path,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_add_emojis_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	const gchar * const *paths,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_remove_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	const gchar         *shortcode,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar **
lattice_account_list_emoji_to_share(
	LatticeAccount *self,
	const gchar    *room_id
);

gchar **
lattice_account_list_doubled_emoji(
	LatticeAccount *self,
	const gchar    *room_id
);

void
lattice_account_share_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

void
lattice_account_compare_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_compare_emoji_finish(
	LatticeAccount   *self,
	GAsyncResult     *result,
	gchar          ***same,
	gchar          ***different,
	GError          **error
);

void
lattice_account_remove_doubled_emoji_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar * const *shortcodes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_change_emoji_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

void
lattice_account_set_emote_room_enabled_async(
	LatticeAccount      *self,
	const gchar         *room_id,
	const gchar         *state_key,
	gboolean             enabled,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
lattice_account_set_emote_room_enabled_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
);

G_END_DECLS

#endif /* LATTICE_ACCOUNT_EMOTES_H */
