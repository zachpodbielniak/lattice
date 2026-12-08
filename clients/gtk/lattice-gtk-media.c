/* lattice-gtk-media.c - thumbnails, avatars, the image viewer, downloads and playback
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every byte comes from liblattice: lattice_app_download_media_async()
 * (authenticated media, encrypted attachments decrypted and checked, the
 * demo's generated images) and every image is decoded by
 * lattice_media_decode_image() at the size it is drawn, never at a
 * stranger's 20000x20000.  This file only turns RGBA into GdkTextures,
 * keeps a small cache of them and swaps them into the widgets that asked,
 * if those widgets still want them (rows are recycled).
 *
 *   thumbnails  replace the BlurHash placeholder in place; images bigger
 *               than media.auto_download_max_mb wait for a click
 *   avatars     AdwAvatar custom images, 64 px
 *   viewer      a dialog with the image at up to 1600 px (SCALE_DOWN)
 *   download    a save dialog, then the original bytes to the file
 *   playback    audio and video through GtkMediaFile (GStreamer when GTK
 *               has it), from memory
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* Cache entries kept before the cache is emptied (textures are small). */
#define MEDIA_CACHE_MAX (256)

typedef struct
{
	LatticeGtkBackend *backend;
	GWeakRef           target;     /* GtkPicture or AdwAvatar */
	gchar             *key;        /* "mxc@WxH" */
	guint              w;
	guint              h;
	gboolean           avatar;
} Load;

static void
load_free(
	Load *load
){
	g_weak_ref_clear(&load->target);
	g_free(load->key);
	g_free(load);
}

static gchar *
cache_key(
	const gchar *mxc,
	guint        w,
	guint        h
){
	return g_strdup_printf("%s@%ux%u", mxc, w, h);
}

static GHashTable *
cache(
	LatticeGtkBackend *self
){
	if (self->textures == NULL)
		self->textures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	return self->textures;
}

/* Puts @texture into @target if it still asks for @key. */
static void
apply(
	GObject     *target,
	const gchar *key,
	GdkTexture  *texture
){
	if (g_strcmp0(g_object_get_data(target, "lattice-media-key"), key) != 0)
		return;
	if (ADW_IS_AVATAR(target))
		adw_avatar_set_custom_image(ADW_AVATAR(target), GDK_PAINTABLE(texture));
	else if (GTK_IS_PICTURE(target))
		gtk_picture_set_paintable(GTK_PICTURE(target), GDK_PAINTABLE(texture));
}

/* RGBA from the library into a texture. */
static GdkTexture *
texture_from(
	GBytes  *encoded,
	guint    w,
	guint    h,
	GError **error
){
	g_autoptr(GBytes) rgba = NULL;
	guint width;
	guint height;

	rgba = lattice_media_decode_image(encoded, w, h, &width, &height, error);
	if (rgba == NULL)
		return NULL;
	return gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_R8G8B8A8, rgba, (gsize)width * 4);
}

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Load *load;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GObject) target = NULL;

	load = user_data;
	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes != NULL)
		texture = texture_from(bytes, load->w, load->h, &error);
	target = g_weak_ref_get(&load->target);
	if (texture != NULL)
	{
		if (g_hash_table_size(cache(load->backend)) >= MEDIA_CACHE_MAX)
			g_hash_table_remove_all(cache(load->backend));
		g_hash_table_replace(cache(load->backend), g_strdup(load->key), g_object_ref(texture));
		if (target != NULL)
			apply(target, load->key, texture);
	}
	else if (error != NULL)
		g_debug("media %s: %s", load->avatar ? "avatar" : "thumbnail", error->message);
	load_free(load);
}

/* Fetches @mxc at @w x @h into @target (cached), replacing what it shows. */
static void
load_into(
	LatticeGtkBackend *self,
	GObject           *target,
	const gchar       *mxc,
	guint              w,
	guint              h,
	gboolean           avatar
){
	g_autofree gchar *key = NULL;
	GdkTexture *cached;
	Load *load;

	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://") || self->app == NULL)
		return;
	key = cache_key(mxc, w, h);
	g_object_set_data_full(target, "lattice-media-key", g_strdup(key), g_free);
	cached = g_hash_table_lookup(cache(self), key);
	if (cached != NULL)
	{
		apply(target, key, cached);
		return;
	}
	load = g_new0(Load, 1);
	load->backend = self;
	g_weak_ref_init(&load->target, target);
	load->key = g_steal_pointer(&key);
	load->w = w;
	load->h = h;
	load->avatar = avatar;
	lattice_app_download_media_async(self->app, mxc, w, h, NULL, on_downloaded, load);
}

/**
 * lattice_gtk_media_load_picture:
 * @self: the backend
 * @picture: a GtkPicture showing a placeholder
 * @mxc: the media
 * @w: the width it is drawn at
 * @h: the height it is drawn at
 *
 * Replaces @picture's placeholder with the media once it arrived.
 */
void
lattice_gtk_media_load_picture(
	LatticeGtkBackend *self,
	GtkWidget         *picture,
	const gchar       *mxc,
	guint              w,
	guint              h
){
	/* decoded at twice the size, for HiDPI */
	load_into(self, G_OBJECT(picture), mxc, w * 2, h * 2, FALSE);
}

/**
 * lattice_gtk_media_load_avatar:
 * @self: the backend
 * @avatar: an AdwAvatar (initials until the image arrives)
 * @mxc: (nullable): the avatar, or %NULL
 *
 * Shows the avatar image when there is one (`ui.show_avatars` is the
 * caller's to check).
 */
void
lattice_gtk_media_load_avatar(
	LatticeGtkBackend *self,
	GtkWidget         *avatar,
	const gchar       *mxc
){
	load_into(self, G_OBJECT(avatar), mxc, 96, 96, TRUE);
}

/**
 * lattice_gtk_media_auto_ok:
 * @self: the backend
 * @size: the media's size in bytes (0 when unknown)
 *
 * Returns: whether `media.auto_download_max_mb` lets it load by itself
 */
gboolean
lattice_gtk_media_auto_ok(
	LatticeGtkBackend *self,
	guint64            size
){
	gint64 max;

	max = lattice_config_get_int(lattice_app_get_config(self->app), "media.auto_download_max_mb");
	if (max <= 0)
		return FALSE;
	return size <= (guint64)max * 1024 * 1024;
}

/* ── the viewer ──────────────────────────────────────────────────────── */

/**
 * lattice_gtk_media_view:
 * @self: the backend
 * @item: an image or sticker row
 *
 * A dialog with the image, decoded at most 1600 px wide, scaled down to
 * the dialog (never up).
 */
void
lattice_gtk_media_view(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	AdwDialog *dialog;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *picture;
	GtkWidget *save;
	const gchar *name;

	name = lattice_timeline_item_get_body(item);
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, name != NULL ? name : "Image");
	adw_dialog_set_content_width(dialog, 960);
	adw_dialog_set_content_height(dialog, 720);
	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	save = gtk_button_new_from_icon_name("folder-download-symbolic");
	gtk_widget_set_tooltip_text(save, "Save as\xe2\x80\xa6");
	g_object_set_data_full(G_OBJECT(save), "lattice-item", g_object_ref(item), g_object_unref);
	g_signal_connect_swapped(save, "clicked", G_CALLBACK(lattice_gtk_media_save_clicked), self);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), save);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(picture), GTK_CONTENT_FIT_SCALE_DOWN);
	gtk_picture_set_can_shrink(GTK_PICTURE(picture), TRUE);
	gtk_widget_set_margin_start(picture, 12);
	gtk_widget_set_margin_end(picture, 12);
	gtk_widget_set_margin_bottom(picture, 12);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), picture);
	adw_dialog_set_child(dialog, view);
	load_into(self, G_OBJECT(picture), lattice_timeline_item_get_media_mxc(item), 1600, 1600, FALSE);
	adw_dialog_present(dialog, self->window);
}

/* ── saving ──────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	GFile             *file;
} SaveData;

static void
on_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;

	self = user_data;
	if (!g_file_replace_contents_finish(G_FILE(source), result, NULL, &error))
		lattice_gtk_toast(self, error->message);
	else
		lattice_gtk_toast(self, "Saved");
}

static void
on_save_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveData *save;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	save = user_data;
	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
		lattice_gtk_toast(save->backend, error->message);
	else
		g_file_replace_contents_bytes_async(save->file, bytes, NULL, FALSE, G_FILE_CREATE_PRIVATE, NULL, on_written,
		                                    save->backend);
	g_object_unref(save->file);
	g_free(save);
}

static void
on_save_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GFile) file = NULL;
	g_autofree gchar *mxc = NULL;
	SaveData *save;

	self = user_data;
	mxc = g_strdup(g_object_get_data(source, "lattice-mxc"));
	file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);
	if (file == NULL || mxc == NULL)
		return;
	save = g_new0(SaveData, 1);
	save->backend = self;
	save->file = g_steal_pointer(&file);
	lattice_app_download_media_async(self->app, mxc, 0, 0, NULL, on_save_bytes, save);
}

/**
 * lattice_gtk_media_save:
 * @self: the backend
 * @item: a media row
 *
 * Asks where to save the original (the message's file name as the
 * suggestion: plain text, a name only), then downloads it there.
 */
void
lattice_gtk_media_save(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	GtkFileDialog *dialog;
	g_autofree gchar *name = NULL;
	const gchar *body;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return;
	body = lattice_timeline_item_get_body(item);
	/* only the last path component, never a directory a stranger chose */
	name = (body != NULL && *body != '\0') ? g_path_get_basename(body) : g_strdup("download");
	if (g_strcmp0(name, ".") == 0 || g_strcmp0(name, "..") == 0 || g_strcmp0(name, "/") == 0)
	{
		g_free(name);
		name = g_strdup("download");
	}
	dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Save as");
	gtk_file_dialog_set_initial_name(dialog, name);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-mxc", g_strdup(lattice_timeline_item_get_media_mxc(item)),
	                       g_free);
	gtk_file_dialog_save(dialog, GTK_WINDOW(self->window), NULL, on_save_chosen, self);
	g_object_unref(dialog);
}

/**
 * lattice_gtk_media_save_clicked:
 * @self: the backend
 * @button: a button carrying "lattice-item"
 *
 * A save button's handler.
 */
void
lattice_gtk_media_save_clicked(
	LatticeGtkBackend *self,
	GtkWidget         *button
){
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(button), "lattice-item");

	if (item != NULL)
		lattice_gtk_media_save(self, item);
}

/* ── playback ────────────────────────────────────────────────────────── */

static void
on_play_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GtkWidget *video;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GInputStream) stream = NULL;
	g_autoptr(GtkMediaStream) media = NULL;
	LatticeGtkBackend *self;

	video = user_data;
	self = g_object_get_data(G_OBJECT(video), "lattice-backend");
	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (bytes == NULL)
	{
		if (self != NULL)
			lattice_gtk_toast(self, error->message);
		g_object_unref(video);
		return;
	}
	stream = g_memory_input_stream_new_from_bytes(bytes);
	media = gtk_media_file_new_for_input_stream(stream);
	gtk_video_set_media_stream(GTK_VIDEO(video), media);
	gtk_media_stream_play(media);
	g_object_unref(video);
}

/**
 * lattice_gtk_media_play:
 * @self: the backend
 * @item: an audio or video row
 *
 * Plays the media in a small dialog through GtkMediaFile (GStreamer when
 * GTK was built with it; otherwise GTK shows that it cannot play).  The
 * download respects `media.auto_download_max_mb` only for automatic
 * loads; this is the user's click.
 */
void
lattice_gtk_media_play(
	LatticeGtkBackend   *self,
	LatticeTimelineItem *item
){
	AdwDialog *dialog;
	GtkWidget *view;
	GtkWidget *video;
	gboolean audio;

	if (lattice_timeline_item_get_media_mxc(item) == NULL)
		return;
	audio = lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_AUDIO;
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, lattice_timeline_item_get_body(item) != NULL ? lattice_timeline_item_get_body(item)
	                                                                          : (audio ? "Audio" : "Video"));
	adw_dialog_set_content_width(dialog, audio ? 420 : 800);
	adw_dialog_set_content_height(dialog, audio ? 160 : 560);
	view = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), adw_header_bar_new());
	video = gtk_video_new();
	gtk_video_set_autoplay(GTK_VIDEO(video), TRUE);
	g_object_set_data(G_OBJECT(video), "lattice-backend", self);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), video);
	adw_dialog_set_child(dialog, view);
	adw_dialog_present(dialog, self->window);
	lattice_app_download_media_async(self->app, lattice_timeline_item_get_media_mxc(item), 0, 0, NULL, on_play_bytes,
	                                 g_object_ref(video));
}

/**
 * lattice_gtk_media_clear:
 * @self: the backend
 *
 * Forgets cached textures (account switch, shutdown).
 */
void
lattice_gtk_media_clear(
	LatticeGtkBackend *self
){
	g_clear_pointer(&self->textures, g_hash_table_unref);
}
