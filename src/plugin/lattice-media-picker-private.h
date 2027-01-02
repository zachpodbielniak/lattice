/* lattice-media-picker-private.h - the plugin manager's and the app's side of a media picker
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_MEDIA_PICKER_PRIVATE_H
#define LATTICE_MEDIA_PICKER_PRIVATE_H

#include "lattice.h"

G_BEGIN_DECLS

/*
 * LatticeMediaPickerSendFunc:
 *
 * Sends a chosen picture to the picker's room as the user: @bytes are
 * checked image bytes, @filename a name lattice chose (letters, digits,
 * dashes, the type's extension).  Completes @task with TRUE, or an error.
 * The app sets it (lattice_app.c: the file goes to a private directory,
 * then the room's chat controller).
 */
typedef void (*LatticeMediaPickerSendFunc)(gpointer             data,
                                           LatticeMediaPicker  *picker,
                                           GBytes              *bytes,
                                           const gchar         *filename,
                                           GTask               *task);

G_GNUC_INTERNAL LatticeMediaPicker *
lattice_media_picker_new_internal(
	LatticePluginManager *manager,
	const gchar          *id,
	const gchar          *plugin_id,
	const gchar          *room_id,
	const gchar          *title
);

G_GNUC_INTERNAL void
lattice_media_picker_set_sender_internal(
	LatticeMediaPicker         *self,
	LatticeMediaPickerSendFunc  send,
	gpointer                    data,
	GDestroyNotify              destroy
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_add_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	const gchar         *title,
	const gchar         *preview_url,
	const gchar         *url,
	guint                width,
	guint                height,
	GError             **error
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_add_card_internal(
	LatticeMediaPicker   *self,
	const gchar          *group,
	const gchar          *token,
	const gchar          *title,
	const gchar          *note,
	const gchar          *detail,
	const gchar          *preview_url,
	const gchar * const  *actions,
	GError              **error
);

G_GNUC_INTERNAL void
lattice_media_picker_update_card_internal(
	LatticeMediaPicker  *self,
	const gchar         *token,
	const gchar         *note,
	const gchar * const *actions
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_done_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	const gchar         *status,
	const gchar         *next,
	GError             **error
);

G_GNUC_INTERNAL void
lattice_media_picker_end_loading_internal(
	LatticeMediaPicker *self,
	const gchar        *status
);

G_GNUC_INTERNAL guint
lattice_media_picker_count_internal(
	LatticeMediaPicker *self
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_has_group_internal(
	LatticeMediaPicker *self,
	const gchar        *group
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_open_group_internal(
	LatticeMediaPicker  *self,
	const gchar         *group,
	GError             **error
);

G_GNUC_INTERNAL gboolean
lattice_media_picker_check_image_internal(
	GBytes       *bytes,
	gchar       **mimetype,
	GError      **error
);

G_GNUC_INTERNAL gchar *
lattice_media_picker_filename_internal(
	const gchar *title,
	const gchar *mimetype
);

G_GNUC_INTERNAL GBytes *
lattice_demo_gif_internal(
	guint seed
);

G_GNUC_INTERNAL LatticeMediaPicker *
lattice_media_picker_new_demo_cards_internal(
	const gchar *room_id
);

G_GNUC_INTERNAL LatticeMediaPicker *
lattice_media_picker_new_demo_internal(
	const gchar *room_id
);

G_END_DECLS

#endif /* LATTICE_MEDIA_PICKER_PRIVATE_H */
