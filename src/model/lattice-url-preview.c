/* lattice-url-preview.c - a link preview (OpenGraph through the homeserver)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * security.url_previews (off by default, security-flagged): when on, the
 * bridge asks the homeserver (matrix-glib's MatrixUrlPreview, from
 * GET /_matrix/client/v1/media/preview_url) about the first link of a
 * message in an unencrypted room, never in an encrypted one, and hangs
 * the answer on the timeline row (lattice_timeline_item_get_url_preview()).
 *
 * Everything in a preview is a stranger's text: the title, description
 * and site name are cleaned to one line of bounded length (control
 * characters and line breaks become spaces, runs of spaces collapse), and
 * the image is kept only as an mxc:// URI, fetched by the frontends
 * through the authenticated media path like any other thumbnail.  A
 * preview without any text is not made.
 */

#include "lattice.h"

#include <string.h>

struct _LatticeUrlPreview
{
	GObject  parent_instance;

	gchar   *url;
	gchar   *title;
	gchar   *description;
	gchar   *site_name;
	gchar   *image_mxc;
	gint     image_width;
	gint     image_height;
};

G_DEFINE_FINAL_TYPE(LatticeUrlPreview, lattice_url_preview, G_TYPE_OBJECT)

static void
lattice_url_preview_finalize(
	GObject *object
){
	LatticeUrlPreview *self;

	self = LATTICE_URL_PREVIEW(object);
	g_free(self->url);
	g_free(self->title);
	g_free(self->description);
	g_free(self->site_name);
	g_free(self->image_mxc);
	G_OBJECT_CLASS(lattice_url_preview_parent_class)->finalize(object);
}

static void
lattice_url_preview_class_init(
	LatticeUrlPreviewClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_url_preview_finalize;
}

static void
lattice_url_preview_init(
	LatticeUrlPreview *self
){
}

/*
 * clean_line:
 *
 * One line of at most @max characters: valid UTF-8, controls and
 * breaks as spaces, spaces collapsed and trimmed; NULL when empty.
 */
static gchar *
clean_line(
	const gchar *text,
	glong        max
){
	g_autofree gchar *valid = NULL;
	GString *out;
	const gchar *p;
	gboolean space;
	glong n;

	if (text == NULL)
		return NULL;
	valid = g_utf8_make_valid(text, -1);
	out = g_string_new(NULL);
	space = TRUE;
	n = 0;
	for (p = valid; *p != '\0' && n < max; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (g_unichar_iscntrl(c) || g_unichar_isspace(c) || c == 0x2028 || c == 0x2029 ||
		    (c >= 0x202a && c <= 0x202e) || (c >= 0x2066 && c <= 0x2069))
		{
			if (!space)
			{
				g_string_append_c(out, ' ');
				n++;
			}
			space = TRUE;
			continue;
		}
		g_string_append_unichar(out, c);
		n++;
		space = FALSE;
	}
	while (out->len > 0 && out->str[out->len - 1] == ' ')
		g_string_truncate(out, out->len - 1);
	if (*p != '\0' && out->len > 0)
		g_string_append(out, "\xe2\x80\xa6");
	if (out->len == 0)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

/**
 * lattice_url_preview_new:
 * @url: the previewed link (`http://` or `https://`)
 * @title: (nullable): the page's title
 * @description: (nullable): its description
 * @site_name: (nullable): the site's name
 * @image_mxc: (nullable): its image as an `mxc://` URI (anything else is
 *   dropped)
 * @image_width: the image's width, 0 when unknown
 * @image_height: the image's height, 0 when unknown
 *
 * A preview with every text cleaned to one bounded line.  %NULL when the
 * URL is not http(s) or there is no title, description or site name.
 *
 * Returns: (transfer full) (nullable): the preview
 */
LatticeUrlPreview *
lattice_url_preview_new(
	const gchar *url,
	const gchar *title,
	const gchar *description,
	const gchar *site_name,
	const gchar *image_mxc,
	gint         image_width,
	gint         image_height
){
	LatticeUrlPreview *self;
	g_autofree gchar *clean_title = NULL;
	g_autofree gchar *clean_description = NULL;
	g_autofree gchar *clean_site = NULL;

	if (url == NULL || !g_utf8_validate(url, -1, NULL) || strlen(url) > 2048 ||
	    (g_ascii_strncasecmp(url, "https://", 8) != 0 && g_ascii_strncasecmp(url, "http://", 7) != 0))
		return NULL;
	clean_title = clean_line(title, LATTICE_URL_PREVIEW_MAX_TITLE);
	clean_description = clean_line(description, LATTICE_URL_PREVIEW_MAX_DESCRIPTION);
	clean_site = clean_line(site_name, 64);
	if (clean_title == NULL && clean_description == NULL && clean_site == NULL)
		return NULL;
	self = g_object_new(LATTICE_TYPE_URL_PREVIEW, NULL);
	self->url = clean_line(url, 2048);
	self->title = g_steal_pointer(&clean_title);
	self->description = g_steal_pointer(&clean_description);
	self->site_name = g_steal_pointer(&clean_site);
	/* remote images are never fetched from http(s): mxc:// only */
	if (image_mxc != NULL && g_str_has_prefix(image_mxc, "mxc://") && strlen(image_mxc) < 512 &&
	    g_utf8_validate(image_mxc, -1, NULL) && strpbrk(image_mxc, " \t\r\n\"'<>") == NULL)
	{
		self->image_mxc = g_strdup(image_mxc);
		self->image_width = CLAMP(image_width, 0, 65535);
		self->image_height = CLAMP(image_height, 0, 65535);
	}
	return self;
}

/**
 * lattice_url_preview_get_url:
 * @self: a #LatticeUrlPreview
 *
 * Returns: (transfer none): the previewed link
 */
const gchar *
lattice_url_preview_get_url(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), NULL);
	return self->url;
}

/**
 * lattice_url_preview_get_title:
 * @self: a #LatticeUrlPreview
 *
 * Returns: (transfer none) (nullable): the title, one clean line
 */
const gchar *
lattice_url_preview_get_title(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), NULL);
	return self->title;
}

/**
 * lattice_url_preview_get_description:
 * @self: a #LatticeUrlPreview
 *
 * Returns: (transfer none) (nullable): the description, one clean line
 */
const gchar *
lattice_url_preview_get_description(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), NULL);
	return self->description;
}

/**
 * lattice_url_preview_get_site_name:
 * @self: a #LatticeUrlPreview
 *
 * Returns: (transfer none) (nullable): the site's name, one clean line
 */
const gchar *
lattice_url_preview_get_site_name(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), NULL);
	return self->site_name;
}

/**
 * lattice_url_preview_get_image_mxc:
 * @self: a #LatticeUrlPreview
 *
 * Returns: (transfer none) (nullable): the image, `mxc://` only (load it
 *   with lattice_app_download_media_async() at thumbnail size)
 */
const gchar *
lattice_url_preview_get_image_mxc(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), NULL);
	return self->image_mxc;
}

/**
 * lattice_url_preview_get_image_width:
 * @self: a #LatticeUrlPreview
 *
 * Returns: the image's width, 0 when unknown
 */
gint
lattice_url_preview_get_image_width(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), 0);
	return self->image_width;
}

/**
 * lattice_url_preview_get_image_height:
 * @self: a #LatticeUrlPreview
 *
 * Returns: the image's height, 0 when unknown
 */
gint
lattice_url_preview_get_image_height(
	LatticeUrlPreview *self
){
	g_return_val_if_fail(LATTICE_IS_URL_PREVIEW(self), 0);
	return self->image_height;
}

/**
 * lattice_url_preview_find_link:
 * @text: (nullable): a message's plain body
 *
 * The link a preview is asked for: the first `http(s)://` URL of the
 * text (lattice_text_find_links()), skipping matrix.to permalinks (they
 * are mentions or event links, never previewed) and links inside inline
 * code.
 *
 * Returns: (transfer full) (nullable): the URL, or %NULL
 */
gchar *
lattice_url_preview_find_link(
	const gchar *text
){
	g_autoptr(GListModel) links = NULL;
	guint ticks = 0;
	guint i;
	guint j = 0;

	if (text == NULL)
		return NULL;
	links = lattice_text_find_links(text);
	for (i = 0; i < g_list_model_get_n_items(links); i++)
	{
		g_autoptr(LatticeTextSpan) span = g_list_model_get_item(links, i);
		const gchar *url = lattice_text_span_get_link(span);

		/* the backticks so far: counted on from the last link */
		for (; j < lattice_text_span_get_start(span); j++)
			if (text[j] == '`')
				ticks++;
		if (ticks % 2 == 1 || url == NULL || g_str_has_prefix(url, "https://matrix.to/"))
			continue;
		return g_strdup(url);
	}
	return NULL;
}
