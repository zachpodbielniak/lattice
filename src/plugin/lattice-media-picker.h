/* lattice-media-picker.h - a plugin's wall of pictures to choose one from and send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MEDIA_PICKER_H
#define LATTICE_MEDIA_PICKER_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

/**
 * LATTICE_MEDIA_PICKER_MAX_ITEMS:
 *
 * The most pictures one picker holds, over all its groups; more are
 * refused (%LATTICE_ERROR_DENIED).
 */
#define LATTICE_MEDIA_PICKER_MAX_ITEMS (200)

/**
 * LATTICE_MEDIA_PICKER_MAX_GROUPS:
 *
 * The most groups (providers, tabs) one picker holds.
 */
#define LATTICE_MEDIA_PICKER_MAX_GROUPS (16)

/**
 * LATTICE_MEDIA_PICKER_MAX_PREVIEW_BYTES:
 *
 * The largest preview lattice reads (2 MiB); a bigger answer is refused
 * before it is decoded (%LATTICE_ERROR_TOO_LARGE).
 */
#define LATTICE_MEDIA_PICKER_MAX_PREVIEW_BYTES (2 * 1024 * 1024)

/**
 * LATTICE_MEDIA_PICKER_MAX_PICK_BYTES:
 *
 * The largest picture lattice downloads to send (16 MiB); the server's
 * own upload limit (`m.upload.size`) applies too, when it is smaller.
 */
#define LATTICE_MEDIA_PICKER_MAX_PICK_BYTES (16 * 1024 * 1024)

/**
 * LATTICE_MEDIA_PICKER_MAX_TOKEN:
 *
 * The longest next-page token a group may carry, in bytes.
 */
#define LATTICE_MEDIA_PICKER_MAX_TOKEN (256)

/**
 * LATTICE_MEDIA_PICKER_MAX_ACTIONS:
 *
 * The most actions a card offers.
 *
 * Since: 0.76.0
 */
#define LATTICE_MEDIA_PICKER_MAX_ACTIONS (4)

#define LATTICE_TYPE_MEDIA_PICKER_ITEM (lattice_media_picker_item_get_type ())

G_DECLARE_FINAL_TYPE(LatticeMediaPickerItem, lattice_media_picker_item, LATTICE, MEDIA_PICKER_ITEM, GObject)

const gchar *
lattice_media_picker_item_get_group(
	LatticeMediaPickerItem *self
);

const gchar *
lattice_media_picker_item_get_title(
	LatticeMediaPickerItem *self
);

guint
lattice_media_picker_item_get_width(
	LatticeMediaPickerItem *self
);

guint
lattice_media_picker_item_get_height(
	LatticeMediaPickerItem *self
);

gboolean
lattice_media_picker_item_get_is_card(
	LatticeMediaPickerItem *self
);

gboolean
lattice_media_picker_item_get_has_preview(
	LatticeMediaPickerItem *self
);

const gchar *
lattice_media_picker_item_get_note(
	LatticeMediaPickerItem *self
);

const gchar *
lattice_media_picker_item_get_detail(
	LatticeMediaPickerItem *self
);

const gchar * const *
lattice_media_picker_item_get_actions(
	LatticeMediaPickerItem *self
);

gboolean
lattice_media_picker_item_get_busy(
	LatticeMediaPickerItem *self
);

#define LATTICE_TYPE_MEDIA_PICKER (lattice_media_picker_get_type ())

G_DECLARE_FINAL_TYPE(LatticeMediaPicker, lattice_media_picker, LATTICE, MEDIA_PICKER, GObject)

LatticeMediaPicker *
lattice_media_picker_new_demo(void);

const gchar *
lattice_media_picker_get_id(
	LatticeMediaPicker *self
);

const gchar *
lattice_media_picker_get_plugin_id(
	LatticeMediaPicker *self
);

const gchar *
lattice_media_picker_get_room_id(
	LatticeMediaPicker *self
);

const gchar *
lattice_media_picker_get_title(
	LatticeMediaPicker *self
);

gchar **
lattice_media_picker_dup_groups(
	LatticeMediaPicker *self
);

GListModel *
lattice_media_picker_get_items(
	LatticeMediaPicker *self,
	const gchar        *group
);

gboolean
lattice_media_picker_get_group_loading(
	LatticeMediaPicker *self,
	const gchar        *group
);

const gchar *
lattice_media_picker_get_group_status(
	LatticeMediaPicker *self,
	const gchar        *group
);

gboolean
lattice_media_picker_get_group_has_more(
	LatticeMediaPicker *self,
	const gchar        *group
);

LatticeMediaPickerItem *
lattice_media_picker_lookup(
	LatticeMediaPicker *self,
	const gchar        *group,
	guint               position
);

gboolean
lattice_media_picker_load_more(
	LatticeMediaPicker  *self,
	const gchar         *group,
	GError             **error
);

gboolean
lattice_media_picker_act(
	LatticeMediaPicker      *self,
	LatticeMediaPickerItem  *item,
	guint                    action,
	GError                 **error
);

void
lattice_media_picker_load_preview_async(
	LatticeMediaPicker     *self,
	LatticeMediaPickerItem *item,
	GCancellable           *cancellable,
	GAsyncReadyCallback     callback,
	gpointer                user_data
);

GBytes *
lattice_media_picker_load_preview_finish(
	LatticeMediaPicker  *self,
	GAsyncResult        *result,
	gchar              **mimetype,
	GError             **error
);

void
lattice_media_picker_choose_async(
	LatticeMediaPicker     *self,
	LatticeMediaPickerItem *item,
	GCancellable           *cancellable,
	GAsyncReadyCallback     callback,
	gpointer                user_data
);

gboolean
lattice_media_picker_choose_finish(
	LatticeMediaPicker  *self,
	GAsyncResult        *result,
	GError             **error
);

void
lattice_media_picker_close(
	LatticeMediaPicker *self
);

gboolean
lattice_media_picker_get_closed(
	LatticeMediaPicker *self
);

G_END_DECLS

#endif /* LATTICE_MEDIA_PICKER_H */
