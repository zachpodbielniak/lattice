/* lattice-media.c - preparing attachments: type sniffing, metadata stripping
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything an attachment goes through before matrix-glib uploads it:
 *
 *   - the type is sniffed from magic bytes first (PNG, JPEG, GIF, WebP),
 *     and only then guessed from the name and content by GIO, so a
 *     renamed file cannot pass as an image;
 *   - `media.strip_metadata` (default on) removes the metadata a photo
 *     leaks: EXIF (camera, time, GPS position), XMP, IPTC and comments
 *     from JPEG; eXIf, tEXt, zTXt, iTXt and tIME chunks from PNG; EXIF and
 *     XMP chunks from WebP.  The pixels and the colour profile are kept
 *     byte for byte.  A file that cannot be parsed is refused rather than
 *     sent with its metadata (fail closed);
 *   - with gdk-pixbuf (PIXBUF=1): `media.compress_images` downscales
 *     images larger than LATTICE_MEDIA_COMPRESS_MAX_DIMENSION and
 *     re-encodes them (which writes no metadata at all), and a BlurHash
 *     placeholder is computed from a small decode.
 *
 * Parsing walks the container structure with every length checked
 * against the buffer before it is used; nothing here trusts a size field.
 * The input is the user's own file, but it may well have come from
 * someone else.
 */

#include "lattice.h"
#include "util/lattice-file-private.h"
#include "media/lattice-media-private.h"

#include <string.h>

#ifdef LATTICE_HAVE_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif

/* ── small readers ───────────────────────────────────────────────────── */

static guint32
rd_be32(
	const guint8 *p
){
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) | ((guint32)p[2] << 8) | (guint32)p[3];
}

static guint32
rd_le32(
	const guint8 *p
){
	return ((guint32)p[3] << 24) | ((guint32)p[2] << 16) | ((guint32)p[1] << 8) | (guint32)p[0];
}

static guint16
rd_le16(
	const guint8 *p
){
	return (guint16)(p[0] | (p[1] << 8));
}

static guint32
rd_le24(
	const guint8 *p
){
	return (guint32)p[0] | ((guint32)p[1] << 8) | ((guint32)p[2] << 16);
}

static void
wr_le32(
	guint8  *p,
	guint32  v
){
	p[0] = (guint8)(v & 0xFF);
	p[1] = (guint8)((v >> 8) & 0xFF);
	p[2] = (guint8)((v >> 16) & 0xFF);
	p[3] = (guint8)((v >> 24) & 0xFF);
}

static const guint8 png_magic[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };

/* ── type sniffing and probing ───────────────────────────────────────── */

/* The image type from magic bytes alone, or NULL. */
static const gchar *
magic_image_type(
	const guint8 *d,
	gsize         len
){
	if (len >= 8 && memcmp(d, png_magic, 8) == 0)
		return "image/png";
	if (len >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF)
		return "image/jpeg";
	if (len >= 6 && (memcmp(d, "GIF87a", 6) == 0 || memcmp(d, "GIF89a", 6) == 0))
		return "image/gif";
	if (len >= 12 && memcmp(d, "RIFF", 4) == 0 && memcmp(d + 8, "WEBP", 4) == 0)
		return "image/webp";
	return NULL;
}

/*
 * Whether @d begins like a HEIC picture (what iPhones take): an ISO media
 * file whose first box, "ftyp", names one of the still HEVC brands, or
 * the general "mif1" with one of them among the compatible ones.  AVIF
 * and the moving "hevc" and "msf1" are none.
 *
 * Kept apart from magic_image_type(): that one lists what lattice also
 * measures and strips of its metadata, which it cannot do with these
 * (convert_heic() makes a JPEG of one that is sent).
 */
static gboolean
is_heic(
	const guint8 *d,
	gsize         len
){
	static const gchar brands[][5] = { "heic", "heix", "heim", "heis" };
	guint32 size;
	guint32 pos;
	guint i;

	if (d == NULL || len < 16 || memcmp(d + 4, "ftyp", 4) != 0)
		return FALSE;
	size = ((guint32)d[0] << 24) | ((guint32)d[1] << 16) | ((guint32)d[2] << 8) | d[3];
	/* a real one is a few dozen bytes */
	if (size < 16 || size > 1024 || size > len)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(brands); i++)
		if (memcmp(d + 8, brands[i], 4) == 0)
			return TRUE;
	if (memcmp(d + 8, "mif1", 4) != 0)
		return FALSE;
	for (pos = 16; pos + 4 <= size; pos += 4)
		for (i = 0; i < G_N_ELEMENTS(brands); i++)
			if (memcmp(d + pos, brands[i], 4) == 0)
				return TRUE;
	return FALSE;
}

/* A MIME type is only ever "type/subtype" of tame ASCII. */
static gboolean
mimetype_is_tame(
	const gchar *mime
){
	const gchar *p;
	guint slashes;

	if (mime == NULL || *mime == '\0' || strlen(mime) > 127)
		return FALSE;
	slashes = 0;
	for (p = mime; *p != '\0'; p++)
	{
		if (*p == '/')
			slashes++;
		else if (!g_ascii_isalnum(*p) && strchr("+-.", *p) == NULL)
			return FALSE;
	}
	return slashes == 1 && mime[0] != '/' && mime[strlen(mime) - 1] != '/';
}

/**
 * lattice_media_sniff_mimetype:
 * @data: the file's contents
 * @filename: (nullable): its name, a hint only
 *
 * The MIME type of an attachment: magic bytes for the image types lattice
 * shows inline (PNG, JPEG, GIF, WebP), otherwise GIO's guess from the
 * name and content, otherwise `application/octet-stream`.  The result is
 * always a plain `type/subtype` string safe to put in a request header.
 *
 * Returns: (transfer full): the MIME type
 */
gchar *
lattice_media_sniff_mimetype(
	GBytes      *data,
	const gchar *filename
){
	const guint8 *d;
	gsize len;
	const gchar *image;
	g_autofree gchar *content_type = NULL;
	g_autofree gchar *mime = NULL;
	gboolean uncertain;

	d = (data != NULL) ? g_bytes_get_data(data, &len) : NULL;
	if (d == NULL)
		len = 0;
	image = (d != NULL) ? magic_image_type(d, len) : NULL;
	if (image != NULL)
		return g_strdup(image);

	content_type = g_content_type_guess(filename, d, MIN(len, 4096), &uncertain);
	if (content_type != NULL)
		mime = g_content_type_get_mime_type(content_type);
	/* GLib on macOS knows plain text only as "public.text", which it calls
	 * "text" with a wildcard subtype: nothing a request header can carry */
	if (g_strcmp0(mime, "text/*") == 0)
	{
		g_free(mime);
		mime = g_strdup("text/plain");
	}
	/* GLib on Windows asks the registry, and makes up "application/x-ext-..."
	 * for an extension nobody registered */
	if (mime != NULL && g_str_has_prefix(mime, "application/x-ext-"))
	{
		gboolean text = d != NULL && len > 0 && g_utf8_validate((const gchar *)d, (gssize)len, NULL);

		g_free(mime);
		mime = text ? g_strdup("text/plain") : NULL;
	}
	/* never claim an image type the magic bytes did not confirm */
	if (mime != NULL && mimetype_is_tame(mime) && !g_str_has_prefix(mime, "image/"))
		return g_steal_pointer(&mime);
	return g_strdup("application/octet-stream");
}

/**
 * lattice_media_is_heic:
 * @mimetype: (nullable): the type its sender gave a picture
 * @filename: (nullable): the name its sender gave it
 *
 * Whether a picture is sent as HEIC, the format iPhones take photos in:
 * by its type, or by its name when the type says nothing.  Homeservers
 * make no thumbnails of these, so a frontend asks for the original.  Only
 * the sender's word: the bytes decide how it is decoded.
 *
 * Returns: %TRUE for a picture sent as HEIC
 *
 * Since: 0.73.0
 */
gboolean
lattice_media_is_heic(
	const gchar *mimetype,
	const gchar *filename
){
	const gchar *dot;

	if (mimetype != NULL && (g_ascii_strcasecmp(mimetype, "image/heic") == 0 ||
	                         g_ascii_strcasecmp(mimetype, "image/heif") == 0))
		return TRUE;
	/* any other picture type is taken at its word */
	if (mimetype != NULL && g_ascii_strncasecmp(mimetype, "image/", 6) == 0)
		return FALSE;
	dot = filename != NULL ? strrchr(filename, '.') : NULL;
	return dot != NULL && (g_ascii_strcasecmp(dot, ".heic") == 0 || g_ascii_strcasecmp(dot, ".heif") == 0);
}

/**
 * lattice_media_suggest_filename:
 * @filename: (nullable): the name its sender gave a file
 * @mimetype: (nullable): the type its sender gave it
 *
 * The name to offer when a received file is saved: only the last path
 * component (never a directory a stranger chose), "download" when nothing
 * is left, and with an ending when it has none and the type is a common
 * one, so that other programs know what a "Voice message" is.
 *
 * Returns: (transfer full): one path component
 */
gchar *
lattice_media_suggest_filename(
	const gchar *filename,
	const gchar *mimetype
){
	static const struct
	{
		const gchar *mimetype;
		const gchar *ending;
	} endings[] = {
		{ "image/png", "png" }, { "image/jpeg", "jpg" }, { "image/gif", "gif" }, { "image/webp", "webp" },
		{ "image/heic", "heic" }, { "image/heif", "heif" },
		{ "video/mp4", "mp4" }, { "video/webm", "webm" }, { "video/quicktime", "mov" },
		{ "audio/ogg", "ogg" }, { "audio/mpeg", "mp3" }, { "audio/mp4", "m4a" }, { "audio/flac", "flac" },
		{ "audio/wav", "wav" }, { "audio/x-wav", "wav" }, { "audio/webm", "webm" }, { "audio/aac", "aac" },
		{ "text/plain", "txt" }, { "application/pdf", "pdf" }
	};
	g_autofree gchar *name = NULL;
	g_autofree gchar *portable = NULL;
	g_autofree gchar *type = NULL;
	const gchar *dot;
	const gchar *p;
	gsize length;
	guint i;

	name = (filename != NULL && *filename != '\0') ? g_path_get_basename(filename) : g_strdup("download");
	if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 || strcmp(name, G_DIR_SEPARATOR_S) == 0)
	{
		g_free(name);
		name = g_strdup("download");
	}
	portable = lattice_file_portable_name_internal(name);
	g_free(name);
	name = g_steal_pointer(&portable);
	/* an ending: up to 8 letters and digits after a dot inside the name */
	dot = strrchr(name, '.');
	if (dot != NULL && dot != name && dot[1] != '\0' && strlen(dot + 1) <= 8)
	{
		for (p = dot + 1; g_ascii_isalnum(*p); p++)
			;
		if (*p == '\0')
			return g_steal_pointer(&name);
	}
	if (mimetype == NULL)
		return g_steal_pointer(&name);
	/* "audio/ogg; codecs=opus" */
	length = strcspn(mimetype, "; ");
	type = g_ascii_strdown(mimetype, (gssize)length);
	for (i = 0; i < G_N_ELEMENTS(endings); i++)
		if (strcmp(type, endings[i].mimetype) == 0)
			return g_strconcat(name, ".", endings[i].ending, NULL);
	return g_steal_pointer(&name);
}

/* The frame size from a JPEG's SOFn segment. */
static gboolean
jpeg_dimensions(
	const guint8 *d,
	gsize         len,
	guint        *w,
	guint        *h
){
	gsize pos;

	pos = 2;
	while (pos + 4 <= len)
	{
		guint8 marker;
		guint32 seglen;

		if (d[pos] != 0xFF)
			return FALSE;
		while (pos < len && d[pos] == 0xFF)
			pos++;
		if (pos >= len)
			return FALSE;
		marker = d[pos++];
		if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
			continue;
		if (marker == 0xD9 || marker == 0xDA || pos + 2 > len)
			return FALSE;
		seglen = ((guint32)d[pos] << 8) | d[pos + 1];
		if (seglen < 2 || pos + seglen > len)
			return FALSE;
		/* SOF0..SOF15 except DHT (C4), JPG (C8) and DAC (CC) */
		if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
		{
			if (seglen < 7)
				return FALSE;
			*h = ((guint)d[pos + 3] << 8) | d[pos + 4];
			*w = ((guint)d[pos + 5] << 8) | d[pos + 6];
			return TRUE;
		}
		pos += seglen;
	}
	return FALSE;
}

/**
 * lattice_media_probe_image:
 * @data: an image file's contents
 * @mimetype: (out) (optional) (transfer full): its type
 * @width: (out) (optional): its width in pixels
 * @height: (out) (optional): its height in pixels
 * @error: return location for a #GError
 *
 * Reads the type and dimensions of a PNG, JPEG, GIF or WebP image from its
 * headers, without decoding it.  Dimensions of zero or over
 * %LATTICE_MEDIA_MAX_DIMENSION are refused.
 *
 * Returns: %TRUE for a recognised image (%LATTICE_ERROR_INVALID otherwise)
 */
gboolean
lattice_media_probe_image(
	GBytes  *data,
	gchar  **mimetype,
	guint   *width,
	guint   *height,
	GError **error
){
	const guint8 *d;
	gsize len;
	const gchar *type;
	guint w;
	guint h;
	gboolean ok;

	g_return_val_if_fail(data != NULL, FALSE);
	d = g_bytes_get_data(data, &len);
	type = (d != NULL) ? magic_image_type(d, len) : NULL;
	w = 0;
	h = 0;
	ok = FALSE;
	if (g_strcmp0(type, "image/png") == 0)
	{
		ok = (len >= 24 && memcmp(d + 12, "IHDR", 4) == 0);
		if (ok)
		{
			w = rd_be32(d + 16);
			h = rd_be32(d + 20);
		}
	}
	else if (g_strcmp0(type, "image/jpeg") == 0)
		ok = jpeg_dimensions(d, len, &w, &h);
	else if (g_strcmp0(type, "image/gif") == 0)
	{
		ok = (len >= 10);
		if (ok)
		{
			w = rd_le16(d + 6);
			h = rd_le16(d + 8);
		}
	}
	else if (g_strcmp0(type, "image/webp") == 0 && len >= 30)
	{
		if (memcmp(d + 12, "VP8 ", 4) == 0)
		{
			w = rd_le16(d + 26) & 0x3FFF;
			h = rd_le16(d + 28) & 0x3FFF;
			ok = TRUE;
		}
		else if (memcmp(d + 12, "VP8L", 4) == 0 && d[20] == 0x2F)
		{
			w = 1 + (d[21] | ((guint)(d[22] & 0x3F) << 8));
			h = 1 + ((guint)(d[22] >> 6) | ((guint)d[23] << 2) | ((guint)(d[24] & 0x0F) << 10));
			ok = TRUE;
		}
		else if (memcmp(d + 12, "VP8X", 4) == 0)
		{
			w = 1 + rd_le24(d + 24);
			h = 1 + rd_le24(d + 27);
			ok = TRUE;
		}
	}
	if (!ok || w == 0 || h == 0 || w > LATTICE_MEDIA_MAX_DIMENSION || h > LATTICE_MEDIA_MAX_DIMENSION)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "not a PNG, JPEG, GIF or WebP image of a sensible size");
		return FALSE;
	}
	if (mimetype != NULL)
		*mimetype = g_strdup(type);
	if (width != NULL)
		*width = w;
	if (height != NULL)
		*height = h;
	return TRUE;
}

/* ── JPEG ────────────────────────────────────────────────────────────── */

/*
 * jpeg_drops_segment:
 *
 * Which marker segments carry metadata: APP1 (EXIF with GPS, XMP), APP13
 * (IPTC / Photoshop), COM, and every other APPn except APP0 (JFIF), the
 * ICC profile in APP2 and APP14 (Adobe colour transform), which decoding
 * needs.
 */
static gboolean
jpeg_drops_segment(
	guint8        marker,
	const guint8 *payload,
	gsize         plen
){
	if (marker == 0xFE)
		return TRUE;
	if (marker < 0xE0 || marker > 0xEF)
		return FALSE;
	if (marker == 0xE0 || marker == 0xEE)
		return FALSE;
	if (marker == 0xE2)
		return !(plen >= 12 && memcmp(payload, "ICC_PROFILE\0", 12) == 0);
	return TRUE;
}

static GBytes *
strip_jpeg(
	const guint8  *d,
	gsize          len,
	gboolean      *changed,
	GError       **error
){
	g_autoptr(GByteArray) out = NULL;
	gsize pos;

	if (len < 4 || d[0] != 0xFF || d[1] != 0xD8)
		goto malformed;
	out = g_byte_array_sized_new((guint)MIN(len, G_MAXUINT));
	g_byte_array_append(out, d, 2);
	pos = 2;
	while (pos < len)
	{
		guint8 marker;
		guint8 hdr[2];
		guint32 seglen;

		/* a marker, after any fill bytes */
		if (d[pos] != 0xFF)
			goto malformed;
		while (pos < len && d[pos] == 0xFF)
			pos++;
		if (pos >= len)
			goto malformed;
		marker = d[pos++];
		hdr[0] = 0xFF;
		hdr[1] = marker;
		if (marker == 0xD9)
		{
			g_byte_array_append(out, hdr, 2);
			return g_byte_array_free_to_bytes(g_steal_pointer(&out));
		}
		if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
		{
			g_byte_array_append(out, hdr, 2);
			continue;
		}
		if (pos + 2 > len)
			goto malformed;
		seglen = ((guint32)d[pos] << 8) | d[pos + 1];
		if (seglen < 2 || pos + seglen > len)
			goto malformed;

		if (jpeg_drops_segment(marker, d + pos + 2, seglen - 2))
		{
			*changed = TRUE;
			pos += seglen;
			continue;
		}
		g_byte_array_append(out, hdr, 2);
		g_byte_array_append(out, d + pos, seglen);
		pos += seglen;

		/* after a scan header comes entropy-coded data up to the next
		 * real marker (FF00 is a stuffed byte, FFD0..FFD7 restarts) */
		if (marker == 0xDA)
		{
			gsize start;

			start = pos;
			while (pos < len)
			{
				if (d[pos] == 0xFF && pos + 1 < len)
				{
					guint8 next;

					next = d[pos + 1];
					if (next != 0x00 && next != 0xFF && !(next >= 0xD0 && next <= 0xD7))
						break;
				}
				pos++;
			}
			g_byte_array_append(out, d + start, (guint)(pos - start));
		}
	}
	/* no EOI: a truncated file; keep what was there */
	return g_byte_array_free_to_bytes(g_steal_pointer(&out));

malformed:
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
	                    "the JPEG image is malformed; its metadata cannot be removed");
	return NULL;
}

/* ── PNG ─────────────────────────────────────────────────────────────── */

static gboolean
png_drops_chunk(
	const guint8 *type
){
	return memcmp(type, "eXIf", 4) == 0 || memcmp(type, "tEXt", 4) == 0 || memcmp(type, "zTXt", 4) == 0 ||
	       memcmp(type, "iTXt", 4) == 0 || memcmp(type, "tIME", 4) == 0;
}

static GBytes *
strip_png(
	const guint8  *d,
	gsize          len,
	gboolean      *changed,
	GError       **error
){
	g_autoptr(GByteArray) out = NULL;
	gsize pos;

	if (len < 8 || memcmp(d, png_magic, 8) != 0)
		goto malformed;
	out = g_byte_array_sized_new((guint)MIN(len, G_MAXUINT));
	g_byte_array_append(out, d, 8);
	pos = 8;
	while (pos + 12 <= len)
	{
		guint32 clen;
		const guint8 *type;

		clen = rd_be32(d + pos);
		if (clen > 0x7FFFFFFFu || (gsize)clen > len - pos - 12)
			goto malformed;
		type = d + pos + 4;
		if (png_drops_chunk(type))
			*changed = TRUE;
		else
			g_byte_array_append(out, d + pos, 12 + clen);
		pos += 12 + (gsize)clen;
		if (memcmp(type, "IEND", 4) == 0)
		{
			/* anything after IEND is not part of the image */
			if (pos != len)
				*changed = TRUE;
			return g_byte_array_free_to_bytes(g_steal_pointer(&out));
		}
	}

malformed:
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
	                    "the PNG image is malformed; its metadata cannot be removed");
	return NULL;
}

/* ── WebP ────────────────────────────────────────────────────────────── */

static GBytes *
strip_webp(
	const guint8  *d,
	gsize          len,
	gboolean      *changed,
	GError       **error
){
	g_autoptr(GByteArray) out = NULL;
	gsize pos;
	gsize end;
	gsize vp8x_at;

	if (len < 12 || memcmp(d, "RIFF", 4) != 0 || memcmp(d + 8, "WEBP", 4) != 0)
		goto malformed;
	end = (gsize)rd_le32(d + 4) + 8;
	if (end > len || end < 12)
		goto malformed;
	if (end != len)
		*changed = TRUE;
	out = g_byte_array_sized_new((guint)MIN(len, G_MAXUINT));
	g_byte_array_append(out, d, 12);
	vp8x_at = 0;
	pos = 12;
	while (pos < end)
	{
		guint32 clen;
		gsize padded;

		if (end - pos < 8)
			goto malformed;
		clen = rd_le32(d + pos + 4);
		padded = (gsize)clen + (clen & 1);
		if (padded > end - pos - 8)
			goto malformed;
		if (memcmp(d + pos, "EXIF", 4) == 0 || memcmp(d + pos, "XMP ", 4) == 0)
			*changed = TRUE;
		else
		{
			if (memcmp(d + pos, "VP8X", 4) == 0 && clen >= 1)
				vp8x_at = out->len + 8;
			g_byte_array_append(out, d + pos, (guint)(8 + padded));
		}
		pos += 8 + padded;
	}
	/* the extended header no longer announces EXIF (0x08) or XMP (0x04) */
	if (vp8x_at != 0)
		out->data[vp8x_at] &= (guint8)~0x0C;
	wr_le32(out->data + 4, out->len - 8);
	return g_byte_array_free_to_bytes(g_steal_pointer(&out));

malformed:
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
	                    "the WebP image is malformed; its metadata cannot be removed");
	return NULL;
}

/* ── orientation ─────────────────────────────────────────────────────── */

/*
 * A camera stores its pixels as the sensor saw them and says in the EXIF
 * block how to turn them.  That one number is no secret and the picture
 * lies on its side without it, so it is read before the metadata goes and
 * put back on its own: a block that holds the Orientation tag and nothing
 * else.
 */
#define EXIF_ORIENTATION_TAG (0x0112)

/* The Orientation (2..8) of a TIFF structure, or 1: upright, none, unreadable. */
static guint
tiff_orientation(
	const guint8 *d,
	gsize         len
){
	gboolean little;
	guint32 at;
	guint n;
	guint i;

	if (len < 10)
		return 1;
	little = memcmp(d, "II*\0", 4) == 0;
	if (!little && memcmp(d, "MM\0*", 4) != 0)
		return 1;
	at = little ? rd_le32(d + 4) : rd_be32(d + 4);
	if (at > len - 2)
		return 1;
	n = little ? rd_le16(d + at) : (((guint)d[at] << 8) | d[at + 1]);
	for (i = 0; i < n; i++)
	{
		gsize entry = (gsize)at + 2 + (gsize)i * 12;
		guint tag;
		guint value;

		if (entry + 12 > len)
			return 1;
		tag = little ? rd_le16(d + entry) : (((guint)d[entry] << 8) | d[entry + 1]);
		if (tag != EXIF_ORIENTATION_TAG)
			continue;
		value = little ? rd_le16(d + entry + 8) : (((guint)d[entry + 8] << 8) | d[entry + 9]);
		return (value >= 2 && value <= 8) ? value : 1;
	}
	return 1;
}

/* How an image must be turned to be upright: 1 (as it is) to 8. */
static guint
read_orientation(
	GBytes      *data,
	const gchar *mimetype
){
	const guint8 *d;
	gsize len;
	gsize pos;

	d = g_bytes_get_data(data, &len);
	if (g_strcmp0(mimetype, "image/jpeg") == 0)
	{
		/* the segments before the first scan */
		for (pos = 2; pos + 4 <= len && d[pos] == 0xFF; )
		{
			gsize seglen;

			if (d[pos + 1] == 0xFF)
			{
				pos++;
				continue;
			}
			if (d[pos + 1] == 0xDA || d[pos + 1] == 0xD9)
				break;
			seglen = ((gsize)d[pos + 2] << 8) | d[pos + 3];
			if (seglen < 2 || seglen > len - pos - 2)
				break;
			if (d[pos + 1] == 0xE1 && seglen > 8 && memcmp(d + pos + 4, "Exif\0\0", 6) == 0)
				return tiff_orientation(d + pos + 10, seglen - 8);
			pos += 2 + seglen;
		}
	}
	else if (g_strcmp0(mimetype, "image/png") == 0)
	{
		for (pos = 8; pos + 12 <= len; )
		{
			gsize clen = rd_be32(d + pos);

			if (clen > len - pos - 12)
				break;
			if (memcmp(d + pos + 4, "eXIf", 4) == 0)
				return tiff_orientation(d + pos + 8, clen);
			pos += 12 + clen;
		}
	}
	else if (g_strcmp0(mimetype, "image/webp") == 0)
	{
		for (pos = 12; pos + 8 <= len; )
		{
			gsize clen = rd_le32(d + pos + 4);

			if (clen > len - pos - 8)
				break;
			if (memcmp(d + pos, "EXIF", 4) == 0)
			{
				gsize skip = (clen >= 6 && memcmp(d + pos + 8, "Exif\0\0", 6) == 0) ? 6 : 0;

				return tiff_orientation(d + pos + 8 + skip, clen - skip);
			}
			pos += 8 + clen + (clen & 1);
		}
	}
	return 1;
}

/* The CRC-32 of a PNG chunk (its type and its data). */
static guint32
png_crc(
	const guint8 *d,
	gsize         len
){
	guint32 crc = 0xFFFFFFFFu;
	gsize i;
	guint bit;

	for (i = 0; i < len; i++)
	{
		crc ^= d[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^ ((crc & 1) != 0 ? 0xEDB88320u : 0);
	}
	return crc ^ 0xFFFFFFFFu;
}

/*
 * write_orientation:
 *
 * @data (an image whose metadata is gone) with an EXIF block that holds
 * @orientation only, where its format wants it: after a JPEG's JFIF
 * header, after a PNG's IHDR, at the end of an extended WebP.
 *
 * Returns: (transfer full): the image, or @data itself where there is no
 *   place for it
 */
static GBytes *
write_orientation(
	GBytes      *data,
	const gchar *mimetype,
	guint        orientation
){
	guint8 tiff[26] = {
		'M', 'M', 0, 42, 0, 0, 0, 8,               /* big-endian, the directory at 8 */
		0, 1,                                      /* one entry */
		0x01, 0x12, 0, 3, 0, 0, 0, 1, 0, 0, 0, 0,  /* Orientation, SHORT, one value */
		0, 0, 0, 0                                 /* no further directory */
	};
	GByteArray *out;
	const guint8 *d;
	gsize len;
	gsize at;

	d = g_bytes_get_data(data, &len);
	tiff[19] = (guint8)orientation;
	if (len > G_MAXUINT - 64)
		return g_bytes_ref(data);
	if (g_strcmp0(mimetype, "image/jpeg") == 0)
	{
		static const guint8 head[] = { 0xFF, 0xE1, 0, 2 + 6 + sizeof tiff, 'E', 'x', 'i', 'f', 0, 0 };

		at = 2;
		if (len >= 6 && d[2] == 0xFF && d[3] == 0xE0)
			at = 4 + (((gsize)d[4] << 8) | d[5]);
		if (at > len)
			return g_bytes_ref(data);
		out = g_byte_array_sized_new((guint)(len + sizeof head + sizeof tiff));
		g_byte_array_append(out, d, (guint)at);
		g_byte_array_append(out, head, sizeof head);
		g_byte_array_append(out, tiff, sizeof tiff);
		g_byte_array_append(out, d + at, (guint)(len - at));
		return g_byte_array_free_to_bytes(out);
	}
	if (g_strcmp0(mimetype, "image/png") == 0 && len >= 33)
	{
		guint8 chunk[4 + 4 + sizeof tiff + 4] = { 0, 0, 0, sizeof tiff, 'e', 'X', 'I', 'f' };
		guint32 crc;

		memcpy(chunk + 8, tiff, sizeof tiff);
		crc = GUINT32_TO_BE(png_crc(chunk + 4, 4 + sizeof tiff));
		memcpy(chunk + 8 + sizeof tiff, &crc, 4);
		out = g_byte_array_sized_new((guint)(len + sizeof chunk));
		g_byte_array_append(out, d, 33);   /* the signature and IHDR */
		g_byte_array_append(out, chunk, sizeof chunk);
		g_byte_array_append(out, d + 33, (guint)(len - 33));
		return g_byte_array_free_to_bytes(out);
	}
	if (g_strcmp0(mimetype, "image/webp") == 0 && len >= 30 && memcmp(d + 12, "VP8X", 4) == 0)
	{
		static const guint8 head[] = { 'E', 'X', 'I', 'F', sizeof tiff, 0, 0, 0 };

		out = g_byte_array_sized_new((guint)(len + sizeof head + sizeof tiff));
		g_byte_array_append(out, d, (guint)len);
		g_byte_array_append(out, head, sizeof head);
		g_byte_array_append(out, tiff, sizeof tiff);
		out->data[20] |= 0x08;   /* the extended header announces it */
		wr_le32(out->data + 4, out->len - 8);
		return g_byte_array_free_to_bytes(out);
	}
	return g_bytes_ref(data);
}

/**
 * lattice_media_strip_metadata:
 * @data: an image file's contents
 * @mimetype: (nullable): its type; %NULL sniffs it
 * @changed: (out) (optional): whether anything was removed
 * @error: return location for a #GError
 *
 * Removes metadata from a JPEG (EXIF including GPS, XMP, IPTC, comments),
 * PNG (eXIf, tEXt, zTXt, iTXt, tIME) or WebP (EXIF, XMP) image without
 * touching its pixels.  Other types are returned unchanged.  A JPEG, PNG
 * or WebP that cannot be parsed fails with %LATTICE_ERROR_INVALID: the
 * caller must not upload the original instead.
 *
 * Returns: (transfer full) (nullable): the cleaned bytes (a new reference
 *   to @data when nothing applied)
 */
GBytes *
lattice_media_strip_metadata(
	GBytes       *data,
	const gchar  *mimetype,
	gboolean     *changed,
	GError      **error
){
	const guint8 *d;
	gsize len;
	gboolean did;
	g_autofree gchar *sniffed = NULL;
	GBytes *result;

	g_return_val_if_fail(data != NULL, NULL);
	if (changed != NULL)
		*changed = FALSE;
	d = g_bytes_get_data(data, &len);
	if (mimetype == NULL)
	{
		sniffed = lattice_media_sniff_mimetype(data, NULL);
		mimetype = sniffed;
	}
	did = FALSE;
	if (d == NULL || len == 0)
		return g_bytes_ref(data);
	if (g_strcmp0(mimetype, "image/jpeg") == 0)
		result = strip_jpeg(d, len, &did, error);
	else if (g_strcmp0(mimetype, "image/png") == 0)
		result = strip_png(d, len, &did, error);
	else if (g_strcmp0(mimetype, "image/webp") == 0)
		result = strip_webp(d, len, &did, error);
	else
		return g_bytes_ref(data);
	if (result != NULL && changed != NULL)
		*changed = did;
	return result;
}

/**
 * lattice_media_has_metadata:
 * @data: an image file's contents
 * @mimetype: (nullable): its type; %NULL sniffs it
 *
 * Whether lattice_media_strip_metadata() would remove anything.
 *
 * Returns: %TRUE if @data carries metadata lattice strips
 */
gboolean
lattice_media_has_metadata(
	GBytes      *data,
	const gchar *mimetype
){
	g_autoptr(GBytes) stripped = NULL;
	gboolean changed;

	g_return_val_if_fail(data != NULL, FALSE);
	changed = FALSE;
	stripped = lattice_media_strip_metadata(data, mimetype, &changed, NULL);
	return stripped != NULL && changed;
}

/**
 * lattice_media_can_decode:
 *
 * Whether this build decodes images (gdk-pixbuf, `PIXBUF=1`): BlurHash
 * placeholders and `media.compress_images` need it.
 *
 * Returns: %TRUE when images can be decoded
 */
gboolean
lattice_media_can_decode(void)
{
#ifdef LATTICE_HAVE_PIXBUF
	return TRUE;
#else
	return FALSE;
#endif
}

/* ── decoding for display ────────────────────────────────────────────── */

#if defined(LATTICE_HAVE_PIXBUF) && !defined(__ANDROID__)
typedef struct
{
	guint    max_w;
	guint    max_h;
	gboolean too_big;
} DecodeSize;

/* The loader announces the source size: refuse giants, scale to fit. */
static void
on_decode_size(
	GdkPixbufLoader *loader,
	gint             width,
	gint             height,
	gpointer         user_data
){
	DecodeSize *size;
	gdouble scale;

	size = user_data;
	if (width <= 0 || height <= 0 || width > LATTICE_MEDIA_MAX_DIMENSION || height > LATTICE_MEDIA_MAX_DIMENSION ||
	    (gint64)width * (gint64)height > LATTICE_MEDIA_MAX_DECODE_PIXELS)
	{
		size->too_big = TRUE;
		gdk_pixbuf_loader_set_size(loader, 1, 1);
		return;
	}
	scale = MIN((gdouble)size->max_w / width, (gdouble)size->max_h / height);
	if (scale < 1.0)
		gdk_pixbuf_loader_set_size(loader, MAX(1, (gint)(width * scale)), MAX(1, (gint)(height * scale)));
}
#endif

/* a program's own decoder (atomic), or NULL */
static LatticeMediaHeicFunc heic_decoder;

/**
 * lattice_media_set_heic_decoder: (skip)
 * @func: (nullable): decodes HEIC outside this process
 *
 * For a system whose decoder is reached through a toolkit, which the library
 * does not use: iOS (clients/ios/lattice-ios-heic.m).  It goes before the
 * library's own.  What @func returns is checked, but it must not decode in
 * this process: the pictures are strangers'.
 *
 * Since: 0.74.0
 */
void
lattice_media_set_heic_decoder(
	LatticeMediaHeicFunc func
){
	g_atomic_pointer_set(&heic_decoder, func);
}

/* Asks the program's decoder, and believes neither its size nor its length. */
static GBytes *
decode_heic_with(
	LatticeMediaHeicFunc  func,
	GBytes               *data,
	guint                 max_width,
	guint                 max_height,
	guint                *width,
	guint                *height,
	GError              **error
){
	g_autoptr(GBytes) rgba = NULL;
	guint w = 0;
	guint h = 0;

	max_width = CLAMP(max_width, 1, 4096);
	max_height = CLAMP(max_height, 1, 4096);
	rgba = func(data, max_width, max_height, LATTICE_MEDIA_MAX_DECODE_PIXELS, &w, &h, error);
	if (rgba == NULL)
		return NULL;
	if (w < 1 || h < 1 || w > max_width || h > max_height || g_bytes_get_size(rgba) != (gsize)w * h * 4)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "this HEIC picture could not be read");
		return NULL;
	}
	*width = w;
	*height = h;
	return g_steal_pointer(&rgba);
}

/*
 * A HEIC picture, already bounded.  A stranger's HEVC goes to a decoder in
 * a process of its own or to nobody: gdk-pixbuf may have a loader for it
 * (on Windows and macOS too), but that one would run here.
 */
static GBytes *
decode_heic(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	guint   *width,
	guint   *height,
	GError **error
){
	LatticeMediaHeicFunc func = g_atomic_pointer_get(&heic_decoder);

	if (func != NULL)
		return decode_heic_with(func, data, max_width, max_height, width, height, error);
#ifdef __ANDROID__
	return lattice_media_decode_still_android(data, max_width, max_height, LATTICE_MEDIA_MAX_DECODE_PIXELS, width,
	                                          height, error);
#elif defined(LATTICE_HAVE_GLYCIN)
	GBytes *rgba;
	g_autoptr(GError) local = NULL;

	rgba = lattice_media_decode_still_glycin(data, max_width, max_height, width, height, &local);
	if (rgba != NULL)
		return rgba;
	/* libheif without its HEVC codec fails like a damaged picture: say both */
	if (g_error_matches(local, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED))
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "this computer has no decoder for HEIC pictures");
	else if (g_error_matches(local, LATTICE_ERROR, LATTICE_ERROR_INVALID))
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
		                    "this HEIC picture is damaged, or its codec (HEVC) is not installed");
	else
		g_propagate_error(error, g_steal_pointer(&local));
	return NULL;
#else
	(void)data;
	(void)max_width;
	(void)max_height;
	(void)width;
	(void)height;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this lattice cannot show HEIC pictures");
	return NULL;
#endif
}

/**
 * lattice_media_decode_image:
 * @data: an encoded image from a stranger (PNG, JPEG, GIF, WebP, HEIC)
 * @max_width: the widest it is drawn, in pixels (1-4096)
 * @max_height: the tallest it is drawn, in pixels (1-4096)
 * @width: (out): the decoded width
 * @height: (out): the decoded height
 * @error: return location for a #GError
 *
 * Decodes media for display, bounded before it is decoded: at most
 * %LATTICE_MEDIA_MAX_DECODE_BYTES of input and
 * %LATTICE_MEDIA_MAX_DECODE_PIXELS of source image, and decoded at (at
 * most) the size it is drawn, keeping the aspect ratio.  Both frontends
 * use it (GTK for thumbnails and avatars, the terminal for kitty/sixel).
 * The type is sniffed from magic bytes; anything else is
 * %LATTICE_ERROR_INVALID.  Without gdk-pixbuf (PIXBUF=0) it fails with
 * %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * HEIC, the format of iPhone photos, is decoded by glycin's sandboxed
 * loader (GLYCIN=1, with libheif and an HEVC codec installed) or
 * Android's own decoder, never in this process by a gdk-pixbuf loader;
 * where there is neither it is %LATTICE_ERROR_NOT_SUPPORTED.  The message
 * of either error is lattice's own and may be shown.
 *
 * Returns: (transfer full): @width x @height RGBA pixels (8 bits per
 *   channel, not premultiplied, rows of @width x 4 bytes), or %NULL
 */
GBytes *
lattice_media_decode_image(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	guint   *width,
	guint   *height,
	GError **error
){
	g_autofree gchar *mimetype = NULL;

	g_return_val_if_fail(data != NULL, NULL);
	g_return_val_if_fail(width != NULL && height != NULL, NULL);
	*width = 0;
	*height = 0;
	if (g_bytes_get_size(data) == 0 || (gint64)g_bytes_get_size(data) > LATTICE_MEDIA_MAX_DECODE_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image is empty or too large");
		return NULL;
	}
	if (is_heic(g_bytes_get_data(data, NULL), g_bytes_get_size(data)))
		return decode_heic(data, max_width, max_height, width, height, error);
	mimetype = lattice_media_sniff_mimetype(data, NULL);
	if (mimetype == NULL || (g_strcmp0(mimetype, "image/png") != 0 && g_strcmp0(mimetype, "image/jpeg") != 0 &&
	                         g_strcmp0(mimetype, "image/gif") != 0 && g_strcmp0(mimetype, "image/webp") != 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an image lattice draws");
		return NULL;
	}
#ifdef __ANDROID__
	return lattice_media_decode_still_android(data, max_width, max_height, LATTICE_MEDIA_MAX_DECODE_PIXELS, width,
	                                          height, error);
#elif defined(LATTICE_HAVE_PIXBUF)
	{
		g_autoptr(GdkPixbufLoader) loader = NULL;
		g_autoptr(GdkPixbuf) rgba = NULL;
		GdkPixbuf *pixbuf;
		DecodeSize size;
		guint8 *out;
		const guint8 *pixels;
		gint w;
		gint h;
		gint stride;
		gint y;

		size.max_w = CLAMP(max_width, 1, 4096);
		size.max_h = CLAMP(max_height, 1, 4096);
		size.too_big = FALSE;
		loader = gdk_pixbuf_loader_new_with_mime_type(mimetype, NULL);
		if (loader == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "no decoder for this image type");
			return NULL;
		}
		g_signal_connect(loader, "size-prepared", G_CALLBACK(on_decode_size), &size);
		if (!gdk_pixbuf_loader_write_bytes(loader, data, NULL) || size.too_big)
		{
			(void)gdk_pixbuf_loader_close(loader, NULL);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
			                    size.too_big ? "the image is too large to show" : "the image could not be read");
			return NULL;
		}
		if (!gdk_pixbuf_loader_close(loader, NULL) || size.too_big)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}
		pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
		if (pixbuf == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}
		/* never trust the loader with the cap: scale once more if needed */
		w = gdk_pixbuf_get_width(pixbuf);
		h = gdk_pixbuf_get_height(pixbuf);
		if ((guint)w > size.max_w || (guint)h > size.max_h)
		{
			gdouble scale = MIN((gdouble)size.max_w / w, (gdouble)size.max_h / h);

			w = MAX(1, (gint)(w * scale));
			h = MAX(1, (gint)(h * scale));
			rgba = gdk_pixbuf_scale_simple(pixbuf, w, h, GDK_INTERP_BILINEAR);
		}
		else
			rgba = g_object_ref(pixbuf);
		if (!gdk_pixbuf_get_has_alpha(rgba))
		{
			GdkPixbuf *with_alpha = gdk_pixbuf_add_alpha(rgba, FALSE, 0, 0, 0);

			g_object_unref(rgba);
			rgba = with_alpha;
		}
		if (rgba == NULL || gdk_pixbuf_get_bits_per_sample(rgba) != 8 || gdk_pixbuf_get_n_channels(rgba) != 4)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}
		w = gdk_pixbuf_get_width(rgba);
		h = gdk_pixbuf_get_height(rgba);
		stride = gdk_pixbuf_get_rowstride(rgba);
		pixels = gdk_pixbuf_read_pixels(rgba);
		out = g_malloc((gsize)w * (gsize)h * 4);
		for (y = 0; y < h; y++)
			memcpy(out + (gsize)y * (gsize)w * 4, pixels + (gsize)y * (gsize)stride, (gsize)w * 4);
		*width = (guint)w;
		*height = (guint)h;
		return g_bytes_new_take(out, (gsize)w * (gsize)h * 4);
	}
#else
	(void)max_width;
	(void)max_height;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "this build cannot decode images (built without gdk-pixbuf)");
	return NULL;
#endif
}

/* ── decoding off the main loop ─────────────────────────────────────── */

typedef struct
{
	GBytes *data;
	guint   max_width;
	guint   max_height;
	guint   width;
	guint   height;
} DecodeJob;

static void
decode_job_free(
	gpointer data
){
	DecodeJob *job = data;

	g_bytes_unref(job->data);
	g_free(job);
}

static void
decode_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	DecodeJob *job = data;
	GError *error = NULL;
	GBytes *rgba;

	(void)source;
	if (g_task_return_error_if_cancelled(task))
		return;
	rgba = lattice_media_decode_image(job->data, job->max_width, job->max_height, &job->width, &job->height,
	                                  &error);
	if (rgba == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, rgba, (GDestroyNotify)g_bytes_unref);
	(void)cancellable;
}

/**
 * lattice_media_decode_image_async:
 * @data: an encoded image from a stranger (PNG, JPEG, GIF, WebP, HEIC)
 * @max_width: the widest it is drawn, in pixels (1-4096)
 * @max_height: the tallest it is drawn, in pixels (1-4096)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the pixels
 * @user_data: data for @callback
 *
 * lattice_media_decode_image() on a worker thread: decoding is CPU work a
 * frontend never does on its UI thread.
 */
void
lattice_media_decode_image_async(
	GBytes              *data,
	guint                max_width,
	guint                max_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	DecodeJob *job;

	g_return_if_fail(data != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_media_decode_image_async);
	job = g_new0(DecodeJob, 1);
	job->data = g_bytes_ref(data);
	job->max_width = max_width;
	job->max_height = max_height;
	g_task_set_task_data(task, job, decode_job_free);
	g_task_run_in_thread(task, decode_thread);
}

/**
 * lattice_media_decode_image_finish:
 * @result: the #GAsyncResult
 * @width: (out): the decoded width
 * @height: (out): the decoded height
 * @error: return location for a #GError
 *
 * Returns: (transfer full): @width x @height RGBA pixels, as
 *   lattice_media_decode_image(), or %NULL
 */
GBytes *
lattice_media_decode_image_finish(
	GAsyncResult  *result,
	guint         *width,
	guint         *height,
	GError       **error
){
	DecodeJob *job;

	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	job = g_task_get_task_data(G_TASK(result));
	*width = job->width;
	*height = job->height;
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── preparing an upload ─────────────────────────────────────────────── */

void
lattice_media_upload_free(
	LatticeMediaUpload *upload
){
	if (upload == NULL)
		return;
	g_clear_pointer(&upload->data, g_bytes_unref);
	g_free(upload->mimetype);
	g_free(upload->filename);
	g_free(upload->blurhash);
	g_free(upload);
}

#ifdef LATTICE_HAVE_PIXBUF
#ifdef __ANDROID__
/* the user's own photo may be larger than a stranger's image: 200 megapixel cameras */
#define OWN_IMAGE_MAX_PIXELS (4 * LATTICE_MEDIA_MAX_DECODE_PIXELS)

/*
 * Decodes @data scaled to fit @max, honouring the EXIF orientation.  The
 * decoder turns the picture itself, for the types whose tag it reads; the
 * tag is therefore taken out first and applied here, once for all types.
 */
static GdkPixbuf *
decode_fit(
	GBytes  *data,
	guint    max,
	GError **error
){
	g_autoptr(GBytes) plain = NULL;
	g_autoptr(GBytes) rgba = NULL;
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	const gchar *type;
	guint orientation;
	guint width = 0;
	guint height = 0;

	type = magic_image_type(g_bytes_get_data(data, NULL), g_bytes_get_size(data));
	orientation = type != NULL ? read_orientation(data, type) : 1;
	if (orientation > 1)
		plain = lattice_media_strip_metadata(data, type, NULL, NULL);
	if (plain == NULL)
	{
		plain = g_bytes_ref(data);
		orientation = 1;
	}
	rgba = lattice_media_decode_still_android(plain, max, max, OWN_IMAGE_MAX_PIXELS, &width, &height, error);
	if (rgba == NULL)
		return NULL;
	pixbuf = gdk_pixbuf_new_from_bytes(rgba, GDK_COLORSPACE_RGB, TRUE, 8, (gint)width, (gint)height,
	                                   (gint)width * 4);
	if (orientation > 1)
	{
		gchar text[2] = { (gchar)('0' + orientation), '\0' };

		gdk_pixbuf_set_option(pixbuf, "orientation", text);
	}
	return gdk_pixbuf_apply_embedded_orientation(pixbuf);
}
#else
typedef struct
{
	guint max;      /* fit within max x max */
	guint orig_w;
	guint orig_h;
} SizeHint;

static void
on_size_prepared(
	GdkPixbufLoader *loader,
	gint             width,
	gint             height,
	gpointer         user_data
){
	SizeHint *hint;
	gdouble scale;

	hint = user_data;
	hint->orig_w = (guint)MAX(width, 0);
	hint->orig_h = (guint)MAX(height, 0);
	if (width <= 0 || height <= 0)
		return;
	if ((guint)width <= hint->max && (guint)height <= hint->max)
		return;
	scale = MIN((gdouble)hint->max / width, (gdouble)hint->max / height);
	gdk_pixbuf_loader_set_size(loader, MAX(1, (gint)(width * scale)), MAX(1, (gint)(height * scale)));
}

/* Decodes @data scaled to fit @max, honouring the EXIF orientation. */
static GdkPixbuf *
decode_fit(
	GBytes  *data,
	guint    max,
	GError **error
){
	g_autoptr(GdkPixbufLoader) loader = NULL;
	GdkPixbuf *pixbuf;
	SizeHint hint;
	const guint8 *d;
	const gchar *type;
	guint orientation;
	gsize len;

	hint.max = max;
	hint.orig_w = 0;
	hint.orig_h = 0;
	loader = gdk_pixbuf_loader_new();
	g_signal_connect(loader, "size-prepared", G_CALLBACK(on_size_prepared), &hint);
	d = g_bytes_get_data(data, &len);
	if (!gdk_pixbuf_loader_write(loader, d, len, error))
	{
		gdk_pixbuf_loader_close(loader, NULL);
		return NULL;
	}
	if (!gdk_pixbuf_loader_close(loader, error))
		return NULL;
	pixbuf = gdk_pixbuf_loader_get_pixbuf(loader);
	if (pixbuf == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be decoded");
		return NULL;
	}
	/* not every loader reads the tag (PNG, WebP): what one said stays */
	type = magic_image_type(d, len);
	orientation = type != NULL ? read_orientation(data, type) : 1;
	if (orientation > 1)
	{
		gchar text[2] = { (gchar)('0' + orientation), '\0' };

		gdk_pixbuf_set_option(pixbuf, "orientation", text);
	}
	return gdk_pixbuf_apply_embedded_orientation(pixbuf);
}
#endif

/* A 4x3 BlurHash of @data, from a decode at most 64 pixels wide. */
static gchar *
compute_blurhash(
	GBytes *data
){
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	const guint8 *pixels;
	gsize length;

	pixbuf = decode_fit(data, 64, NULL);
	if (pixbuf == NULL || gdk_pixbuf_get_bits_per_sample(pixbuf) != 8)
		return NULL;
	pixels = gdk_pixbuf_read_pixels(pixbuf);
	length = gdk_pixbuf_get_byte_length(pixbuf);
	return lattice_blurhash_encode(pixels, length, (guint)gdk_pixbuf_get_width(pixbuf),
	                               (guint)gdk_pixbuf_get_height(pixbuf), (guint)gdk_pixbuf_get_rowstride(pixbuf),
	                               (guint)gdk_pixbuf_get_n_channels(pixbuf), 4, 3, NULL);
}

/*
 * compress_image:
 *
 * Downscales to fit @max pixels a side and re-encodes:
 * JPEG (quality 85) without alpha, PNG with it.  gdk-pixbuf writes no
 * metadata unless asked to, so the result is clean as well.
 */
static gboolean
compress_image(
	LatticeMediaUpload  *upload,
	guint                max,
	GError             **error
){
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	gchar *buffer;
	gsize size;
	gboolean alpha;

	pixbuf = decode_fit(upload->data, max, error);
	if (pixbuf == NULL)
		return FALSE;
	/* Android's decoder always gives an alpha channel; a JPEG has none */
	alpha = gdk_pixbuf_get_has_alpha(pixbuf) && g_strcmp0(upload->mimetype, "image/jpeg") != 0;
	buffer = NULL;
	if (!gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, alpha ? "png" : "jpeg", error,
	                               alpha ? NULL : "quality", alpha ? NULL : "85", NULL))
		return FALSE;
	g_bytes_unref(upload->data);
	upload->data = g_bytes_new_take(buffer, size);
	g_free(upload->mimetype);
	upload->mimetype = g_strdup(alpha ? "image/png" : "image/jpeg");
	upload->width = (guint)gdk_pixbuf_get_width(pixbuf);
	upload->height = (guint)gdk_pixbuf_get_height(pixbuf);
	upload->compressed = TRUE;
	upload->stripped = TRUE;
	return TRUE;
}
#endif

/*
 * convert_heic:
 *
 * Makes an iPhone's photo one that can be sent without its metadata.
 * lattice cannot take EXIF and GPS out of a HEIC, so it is decoded (by
 * decode_heic(): never in this process) and written anew from its pixels
 * alone, at most @max a side: as JPEG, or PNG when it is see-through.  One
 * that cannot be converted is not sent (fail closed).
 */
static gboolean
convert_heic(
	LatticeMediaUpload  *upload,
	guint                max,
	GError             **error
){
#ifdef LATTICE_HAVE_PIXBUF
	g_autoptr(GBytes) rgba = NULL;
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *stem = NULL;
	const guint8 *pixels;
	guint8 *rgb;
	gchar *buffer;
	gchar *dot;
	gsize count;
	gsize size;
	gsize i;
	guint width;
	guint height;
	gboolean alpha;
	gboolean four;

	rgba = decode_heic(upload->data, max, max, &width, &height, &local);
	if (rgba == NULL)
	{
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			g_propagate_error(error, g_steal_pointer(&local));
		else
			g_set_error(error, LATTICE_ERROR,
			            local->domain == LATTICE_ERROR ? local->code : LATTICE_ERROR_INVALID,
			            "the photo was not sent, its location and other details cannot be removed: %s",
			            local->message);
		return FALSE;
	}
	pixels = g_bytes_get_data(rgba, NULL);
	count = (gsize)width * height;
	alpha = FALSE;
	for (i = 0; i < count && !alpha; i++)
		alpha = pixels[i * 4 + 3] != 0xFF;
	/* a JPEG has no fourth channel; but gdk-pixbuf's writer on Android
	 * takes every picture for RGBA, and refuses one that is not */
#ifdef __ANDROID__
	four = TRUE;
#else
	four = alpha;
#endif
	if (four)
		pixbuf = gdk_pixbuf_new_from_bytes(rgba, GDK_COLORSPACE_RGB, TRUE, 8, (gint)width, (gint)height,
		                                   (gint)width * 4);
	else
	{
		g_autoptr(GBytes) packed = NULL;

		rgb = g_malloc(count * 3);
		for (i = 0; i < count; i++)
			memcpy(rgb + i * 3, pixels + i * 4, 3);
		packed = g_bytes_new_take(rgb, count * 3);
		pixbuf = gdk_pixbuf_new_from_bytes(packed, GDK_COLORSPACE_RGB, FALSE, 8, (gint)width, (gint)height,
		                                   (gint)width * 3);
	}
	buffer = NULL;
	if (!gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, alpha ? "png" : "jpeg", error,
	                               alpha ? NULL : "quality", alpha ? NULL : "90", NULL))
		return FALSE;
	g_bytes_unref(upload->data);
	upload->data = g_bytes_new_take(buffer, size);
	g_free(upload->mimetype);
	upload->mimetype = g_strdup(alpha ? "image/png" : "image/jpeg");
	/* the name says what it is now */
	stem = g_steal_pointer(&upload->filename);
	dot = strrchr(stem, '.');
	if (dot != NULL && dot != stem)
		*dot = '\0';
	upload->filename = g_strconcat(stem, alpha ? ".png" : ".jpg", NULL);
	upload->width = width;
	upload->height = height;
	upload->is_image = TRUE;
	upload->stripped = TRUE;
	return TRUE;
#else
	(void)upload;
	(void)max;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "the photo was not sent: this lattice cannot remove the location and other details "
	                    "from HEIC pictures");
	return FALSE;
#endif
}

/*
 * clean_other:
 *
 * Takes the metadata out of a file that is no JPEG, PNG, GIF or WebP, if it
 * is of a kind that has some.  A HEIC (by its bytes, or something only its
 * name calls one: a sequence, a damaged photo) becomes a JPEG, which
 * everybody can see; without a decoder for it, it stays one and is cleaned
 * like the others.
 */
static gboolean
clean_other(
	LatticeMediaUpload  *upload,
	gboolean             compress_images,
	GError             **error
){
	g_autoptr(GError) local = NULL;
	gboolean heic = is_heic(g_bytes_get_data(upload->data, NULL), g_bytes_get_size(upload->data));

	if (heic || lattice_media_is_heic(NULL, upload->filename))
	{
		if (convert_heic(upload, compress_images ? LATTICE_MEDIA_COMPRESS_MAX_DIMENSION : 4096, &local))
			return TRUE;
		if (g_error_matches(local, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return FALSE;
		}
		g_debug("media: %s", local->message);
	}
	if (!lattice_media_scrub_internal(&upload->data, upload->filename, &upload->stripped, error))
		return FALSE;
	/* so that the others know what it is, by its name too */
	if (heic)
	{
		g_free(upload->mimetype);
		upload->mimetype = g_strdup("image/heic");
	}
	return TRUE;
}

/*
 * lattice_media_prepare_sync:
 *
 * Reads @path (a regular file of at most LATTICE_MEDIA_MAX_UPLOAD_BYTES),
 * sniffs its type and, for images, probes the size, strips metadata (all
 * but which way up the picture is; a HEIC becomes a JPEG; films and other
 * pictures are cleaned where they are, or refused), optionally
 * compresses, and computes a BlurHash.  Runs on a worker thread through
 * lattice_media_prepare_async().
 */
LatticeMediaUpload *
lattice_media_prepare_sync(
	const gchar   *path,
	gboolean       strip_metadata,
	gboolean       compress_images,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GFile) file = NULL;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(LatticeMediaUpload) upload = NULL;
	gchar *contents;
	gsize length;
	gboolean is_inline_type;
	const gchar *magic;
	guint orientation;

	g_return_val_if_fail(path != NULL, NULL);

	/* a regular file, size-capped before it is read */
	file = g_file_new_for_path(path);
	info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                         G_FILE_QUERY_INFO_NONE, cancellable, error);
	if (info == NULL)
		return NULL;
	if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a regular file");
		return NULL;
	}
	if (g_file_info_get_size(info) > LATTICE_MEDIA_MAX_UPLOAD_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the file is larger than 100 MiB");
		return NULL;
	}
	contents = NULL;
	if (!g_file_load_contents(file, cancellable, &contents, &length, NULL, error))
		return NULL;
	if ((gint64)length > LATTICE_MEDIA_MAX_UPLOAD_BYTES)
	{
		g_free(contents);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the file is larger than 100 MiB");
		return NULL;
	}

	upload = g_new0(LatticeMediaUpload, 1);
	upload->data = g_bytes_new_take(contents, length);
	upload->filename = g_filename_display_basename(path);
	upload->mimetype = lattice_media_sniff_mimetype(upload->data, upload->filename);
	upload->is_image = lattice_media_probe_image(upload->data, NULL, &upload->width, &upload->height, NULL);
	/* all but JPEG, PNG and WebP, which are written anew below: films, and
	 * other pictures.  Not sent when it cannot be done */
	magic = magic_image_type(g_bytes_get_data(upload->data, NULL), g_bytes_get_size(upload->data));
	if (strip_metadata && magic == NULL && !clean_other(upload, compress_images, error))
		return NULL;
	is_inline_type = upload->is_image && g_strcmp0(upload->mimetype, "image/gif") != 0;

	/* metadata first: a parse failure refuses the upload.  Whatever the
	 * bytes say they are decides, not whether the size probe could read
	 * them: a JPEG, PNG or WebP the probe rejects (stray bytes between
	 * segments, a panorama past 65535 px) still carries EXIF and GPS,
	 * and goes out stripped or not at all (fail closed) */
	magic = magic_image_type(g_bytes_get_data(upload->data, NULL), g_bytes_get_size(upload->data));
	orientation = magic != NULL ? read_orientation(upload->data, magic) : 1;
	if (strip_metadata && (is_inline_type || (magic != NULL && g_strcmp0(magic, "image/gif") != 0)))
	{
		GBytes *clean;
		gboolean changed;

		clean = lattice_media_strip_metadata(upload->data, magic != NULL ? magic : upload->mimetype, &changed,
		                                     error);
		if (clean == NULL)
			return NULL;
		g_bytes_unref(upload->data);
		upload->data = clean;
		upload->stripped = changed;
		/* a phone's portrait photo stays upright: that much is kept */
		if (orientation > 1)
		{
			clean = write_orientation(upload->data, magic, orientation);
			g_bytes_unref(upload->data);
			upload->data = clean;
		}
	}
	/* the size people see: 5 to 8 lie on their side */
	if (orientation >= 5)
	{
		guint width = upload->width;

		upload->width = upload->height;
		upload->height = width;
	}

#ifdef LATTICE_HAVE_PIXBUF
	if (compress_images && is_inline_type &&
	    (upload->width > LATTICE_MEDIA_COMPRESS_MAX_DIMENSION || upload->height > LATTICE_MEDIA_COMPRESS_MAX_DIMENSION))
	{
		g_autoptr(GError) local = NULL;

		/* a decode failure keeps the (stripped) original */
		if (!compress_image(upload, LATTICE_MEDIA_COMPRESS_MAX_DIMENSION, &local))
			g_debug("media: not compressed: %s", local->message);
	}
	if (upload->is_image)
		upload->blurhash = compute_blurhash(upload->data);
#else
	(void)compress_images;
#endif
	return g_steal_pointer(&upload);
}

typedef struct
{
	gchar    *path;
	gboolean  strip;
	gboolean  compress;
} PrepareData;

static void
prepare_data_free(
	gpointer data
){
	PrepareData *p;

	p = data;
	g_free(p->path);
	g_free(p);
}

static void
prepare_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	PrepareData *p;
	LatticeMediaUpload *upload;
	GError *error;

	(void)source;
	p = task_data;
	error = NULL;
	upload = lattice_media_prepare_sync(p->path, p->strip, p->compress, cancellable, &error);
	if (upload == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, upload, (GDestroyNotify)lattice_media_upload_free);
}

/*
 * lattice_media_prepare_async:
 *
 * lattice_media_prepare_sync() on a worker thread.
 */
void
lattice_media_prepare_async(
	const gchar         *path,
	gboolean             strip_metadata,
	gboolean             compress_images,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	PrepareData *p;

	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_media_prepare_async);
	p = g_new0(PrepareData, 1);
	p->path = g_strdup(path);
	p->strip = strip_metadata;
	p->compress = compress_images;
	g_task_set_task_data(task, p, prepare_data_free);
	g_task_run_in_thread(task, prepare_thread);
}

LatticeMediaUpload *
lattice_media_prepare_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── a picture for a custom emoji ────────────────────────────────────── */

/* The side an emoji's picture is scaled down to: it is drawn at the height
 * of text, larger in a picker and on a dense screen. */
#define EMOJI_MAX_SIDE (256)

typedef struct
{
	gchar    *path;
	gboolean  strip;
	gsize     max_bytes;
} EmojiPrepare;

static void
emoji_prepare_free(
	gpointer data
){
	EmojiPrepare *p = data;

	g_free(p->path);
	g_free(p);
}

#ifdef LATTICE_HAVE_PIXBUF
/* Whether the picture may be more than one frame: scaling it down would
 * leave the first.  A still one with these four bytes in it by chance is
 * only not scaled. */
static gboolean
may_be_animated(
	GBytes *data
){
	gsize len;
	const guint8 *d = g_bytes_get_data(data, &len);
	const gchar *type = magic_image_type(d, len);
	const gchar *mark = g_strcmp0(type, "image/png") == 0 ? "acTL" : g_strcmp0(type, "image/webp") == 0 ? "ANIM" : NULL;
	gsize i;

	if (g_strcmp0(type, "image/gif") == 0)
		return TRUE;
	for (i = 0; mark != NULL && i + 4 <= len; i++)
		if (memcmp(d + i, mark, 4) == 0)
			return TRUE;
	return FALSE;
}
#endif

static void
emoji_prepare_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	EmojiPrepare *p = task_data;
	g_autoptr(LatticeMediaUpload) upload = NULL;
	GError *error = NULL;
	gsize len;
	const guint8 *d;

	(void)source;
	upload = lattice_media_prepare_sync(p->path, p->strip, FALSE, cancellable, &error);
	if (upload == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	d = g_bytes_get_data(upload->data, &len);
	if (!upload->is_image || magic_image_type(d, len) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not a PNG, JPEG, GIF or WebP picture");
		return;
	}
#ifdef LATTICE_HAVE_PIXBUF
	if ((upload->width > EMOJI_MAX_SIDE || upload->height > EMOJI_MAX_SIDE) && !may_be_animated(upload->data) &&
	    !compress_image(upload, EMOJI_MAX_SIDE, &error))
	{
		/* others could not draw it either; the decoder's words are not shown */
		g_debug("media: an emoji's picture could not be read: %s", error->message);
		g_clear_error(&error);
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the picture cannot be read");
		return;
	}
#endif
	if (p->max_bytes > 0 && g_bytes_get_size(upload->data) > p->max_bytes)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
		                        "the picture is larger than %" G_GSIZE_FORMAT " KiB (stickers.max_size_kb)",
		                        p->max_bytes / 1024);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&upload), (GDestroyNotify)lattice_media_upload_free);
}

/*
 * lattice_media_prepare_emoji_async:
 *
 * A picture made ready to be a custom emoji, on a worker thread: a PNG,
 * JPEG, GIF or WebP by its bytes, scaled down to EMOJI_MAX_SIDE unless it
 * may be animated, its metadata removed, refused over @max_bytes.
 * Completed with lattice_media_prepare_finish().
 */
void
lattice_media_prepare_emoji_async(
	const gchar         *path,
	gboolean             strip_metadata,
	gsize                max_bytes,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
	EmojiPrepare *p = g_new0(EmojiPrepare, 1);

	g_task_set_source_tag(task, lattice_media_prepare_emoji_async);
	p->path = g_strdup(path);
	p->strip = strip_metadata;
	p->max_bytes = max_bytes;
	g_task_set_task_data(task, p, emoji_prepare_free);
	g_task_run_in_thread(task, emoji_prepare_thread);
}

/* ── sounds and films from a room ────────────────────────────────────── */

/* A tag of this many ID3v2 blocks in a row is nobody's music. */
#define MAX_ID3_TAGS (8)

/* @text (without its NUL) is at @offset of @p. */
static gboolean
magic_at(
	const guint8 *p,
	gsize         len,
	gsize         offset,
	const gchar  *text
){
	gsize n = strlen(text);

	return len >= n && offset <= len - n && memcmp(p + offset, text, n) == 0;
}

/*
 * mov_names_others:
 *
 * Whether an ISO/QuickTime file is a "reference movie": its movie box holds
 * the addresses of other files (rmra) instead of tracks, and players follow
 * them.  A compressed movie box (cmov) could hide one, so it counts as well.
 */
static gboolean
mov_names_others(
	const guint8 *p,
	gsize         len
){
	gsize at = 0;

	while (len - at >= 8)
	{
		guint64 size = rd_be32(p + at);
		gsize head = 8;
		gsize end;
		gsize in;

		if (size == 1 && len - at >= 16)
		{
			size = ((guint64)rd_be32(p + at + 8) << 32) | rd_be32(p + at + 12);
			head = 16;
		}
		else if (size == 0)
			size = len - at;   /* to the end of the file */
		if (size < head)
			return FALSE;
		end = size > (guint64)(len - at) ? len : at + (gsize)size;
		if (memcmp(p + at + 4, "moov", 4) == 0)
			for (in = at + head; in <= end && end - in >= 8;)
			{
				guint32 child = rd_be32(p + in);

				if (memcmp(p + in + 4, "rmra", 4) == 0 || memcmp(p + in + 4, "cmov", 4) == 0)
					return TRUE;
				if (child < 8 || child > end - in)
					break;
				in += child;
			}
		at = end;
	}
	return FALSE;
}

/* An MPEG audio frame (or an AAC one in ADTS) starts at @p. */
static gboolean
audio_frame(
	const guint8 *p,
	gsize         len
){
	if (len < 4 || p[0] != 0xff || (p[1] & 0xe0) != 0xe0)
		return FALSE;
	if ((p[1] & 0xf6) == 0xf0)
		return (p[2] & 0x3c) <= 0x30;    /* ADTS, a known sample rate */
	return (p[1] & 0x18) != 0x08 && (p[1] & 0x06) != 0 && (p[2] & 0xf0) != 0xf0 && (p[2] & 0x0c) != 0x0c;
}

/* A sound or a film starts at @p, in a container that names no other file. */
static gboolean
media_starts(
	const guint8 *p,
	gsize         len
){
	static const gchar *const starts[] = {
		"\x1a\x45\xdf\xa3",      /* Matroska, WebM */
		"OggS", "fLaC", "ADIF", "FLV\x01", "#!AMR", "MAC ", "wvpk", ".snd", "caff",
		"\x30\x26\xb2\x75\x8e\x66\xcf\x11"    /* ASF: WMA, WMV */
	};
	static const gchar *const boxes[] = { "ftyp", "moov", "mdat", "free", "skip", "wide", "pnot" };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(starts); i++)
		if (magic_at(p, len, 0, starts[i]))
			return TRUE;
	for (i = 0; i < G_N_ELEMENTS(boxes); i++)
		if (magic_at(p, len, 4, boxes[i]))
			return !mov_names_others(p, len);
	if (magic_at(p, len, 0, "RIFF") || magic_at(p, len, 0, "RF64"))
		return magic_at(p, len, 8, "WAVE") || magic_at(p, len, 8, "AVI ");
	if (magic_at(p, len, 0, "FORM"))
		return magic_at(p, len, 8, "AIFF") || magic_at(p, len, 8, "AIFC");
	/* MPEG: a program stream or bare video, transport packets (188 bytes;
	 * 192 with a time stamp before each), AC-3, bare audio frames */
	if (len >= 4 && p[0] == 0 && p[1] == 0 && p[2] == 1 && (p[3] == 0xba || p[3] == 0xb3))
		return TRUE;
	if ((len > 188 && p[0] == 0x47 && p[188] == 0x47) || (len > 196 && p[4] == 0x47 && p[196] == 0x47))
		return TRUE;
	if (len >= 2 && p[0] == 0x0b && p[1] == 0x77)
		return TRUE;
	return audio_frame(p, len);
}

/**
 * lattice_media_check_playable:
 * @bytes: a downloaded (and decrypted) file somebody sent
 * @error: return location for a #GError
 *
 * Whether @bytes may be given to a media player.  Players go by a file's
 * content, not its name or the type its sender claims, and some contents are
 * lists of addresses the player then fetches: HLS, DASH and Smooth Streaming
 * manifests, playlists, SDP, QuickTime reference movies.  Playing such an
 * "attachment" would tell a server of the sender's choice who listens, when,
 * and from where, around `matrix.proxy`.  So only what is known to be a sound
 * or a film itself passes: MP4/QuickTime, Matroska/WebM, Ogg, FLAC, WAV, AVI,
 * MP3 (behind an ID3 tag as well), AAC, AC-3, AMR, AIFF, AU, CAF, APE,
 * WavPack, ASF, FLV and MPEG streams.
 *
 * Does not block, and reads a bounded number of headers, never the media.
 *
 * |[<!-- language="C" -->
 * g_autoptr(GError) error = NULL;
 *
 * if (!lattice_media_check_playable (bytes, &error))
 *   show_message (error->message);
 * ]|
 *
 * Returns: %TRUE if it may be played; otherwise %LATTICE_ERROR_NOT_SUPPORTED
 */
gboolean
lattice_media_check_playable(
	GBytes  *bytes,
	GError **error
){
	const guint8 *p;
	gsize len = 0;
	guint tags;

	g_return_val_if_fail(bytes != NULL, FALSE);
	p = g_bytes_get_data(bytes, &len);
	/* tags before the music are skipped as a player does (what comes after
	 * one is typed again), and the zeros some leave behind them */
	for (tags = 0; tags < MAX_ID3_TAGS && magic_at(p, len, 0, "ID3") && len >= 10; tags++)
	{
		gsize size = ((gsize)(p[6] & 0x7f) << 21) | ((gsize)(p[7] & 0x7f) << 14) | ((gsize)(p[8] & 0x7f) << 7) |
		             (gsize)(p[9] & 0x7f);

		size += (p[5] & 0x10) != 0 ? 20 : 10;    /* the header, and a footer */
		if (size > len)
			break;
		p += size;
		len -= size;
		while (len > 0 && *p == 0)
		{
			p++;
			len--;
		}
	}
	if (len > 0 && media_starts(p, len))
		return TRUE;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "This file is no sound or film lattice knows, and it may point to other addresses: it is not played");
	return FALSE;
}

/* ── the server's upload limit ───────────────────────────────────────── */

/**
 * lattice_media_check_upload_size:
 * @size: the bytes about to be uploaded
 * @limit: the homeserver's limit (`m.upload.size`), 0 when unknown
 * @error: return location for a #GError
 *
 * Whether @size fits the homeserver's upload limit.  Callers check before
 * any upload starts, so a file the server would refuse never leaves the
 * machine; an unknown limit (0) lets everything through (the server
 * still has the last word).
 *
 * Returns: %TRUE if the upload may go ahead; otherwise
 *   %LATTICE_ERROR_TOO_LARGE with both sizes in the message
 */
gboolean
lattice_media_check_upload_size(
	guint64  size,
	guint64  limit,
	GError **error
){
	g_autofree gchar *have = NULL;
	g_autofree gchar *max = NULL;

	if (limit == 0 || size <= limit)
		return TRUE;
	have = g_format_size(size);
	max = g_format_size(limit);
	g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
	            "This file is %s; the server accepts uploads of at most %s", have, max);
	return FALSE;
}
