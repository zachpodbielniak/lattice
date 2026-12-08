/* lattice-url-preview.h - a link preview (OpenGraph through the homeserver)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#ifndef LATTICE_URL_PREVIEW_H
#define LATTICE_URL_PREVIEW_H

#if !defined(LATTICE_INSIDE) && !defined(LATTICE_COMPILATION)
#error "Only <lattice.h> can be included directly."
#endif

#include <glib-object.h>

G_BEGIN_DECLS

/**
 * LATTICE_URL_PREVIEW_MAX_TITLE:
 *
 * A preview's title is cut to this many characters (one line).
 */
#define LATTICE_URL_PREVIEW_MAX_TITLE (200)

/**
 * LATTICE_URL_PREVIEW_MAX_DESCRIPTION:
 *
 * A preview's description is cut to this many characters (one line).
 */
#define LATTICE_URL_PREVIEW_MAX_DESCRIPTION (400)

#define LATTICE_TYPE_URL_PREVIEW (lattice_url_preview_get_type ())

G_DECLARE_FINAL_TYPE(LatticeUrlPreview, lattice_url_preview, LATTICE, URL_PREVIEW, GObject)

LatticeUrlPreview *
lattice_url_preview_new(
	const gchar *url,
	const gchar *title,
	const gchar *description,
	const gchar *site_name,
	const gchar *image_mxc,
	gint         image_width,
	gint         image_height
);

const gchar *
lattice_url_preview_get_url(
	LatticeUrlPreview *self
);

const gchar *
lattice_url_preview_get_title(
	LatticeUrlPreview *self
);

const gchar *
lattice_url_preview_get_description(
	LatticeUrlPreview *self
);

const gchar *
lattice_url_preview_get_site_name(
	LatticeUrlPreview *self
);

const gchar *
lattice_url_preview_get_image_mxc(
	LatticeUrlPreview *self
);

gint
lattice_url_preview_get_image_width(
	LatticeUrlPreview *self
);

gint
lattice_url_preview_get_image_height(
	LatticeUrlPreview *self
);

gchar *
lattice_url_preview_find_link(
	const gchar *text
);

G_END_DECLS

#endif /* LATTICE_URL_PREVIEW_H */
