/* lattice-sticker.c - one sticker or custom emoji
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeSticker is a shortcode plus an image: a local file (local
 * packs) and/or an `mxc://` URI (Matrix packs), with its MSC2545 `info`.
 * Images are untrusted: they are identified by their magic bytes (PNG,
 * JPEG, GIF and WebP only, never by file name), size-capped before being
 * read, and their declared dimensions are bounded before anything
 * decodes them.  Remote images are only ever `mxc://` URIs: an
 * `http(s)://` URL from a pack is refused, so no pack can make lattice
 * contact a third party.
 */

#include "lattice.h"
#include "sticker/lattice-sticker-private.h"

#include <string.h>
#include <glib/gstdio.h>

static const GFlagsValue usage_values[] = {
	{ LATTICE_STICKER_USAGE_NONE, "LATTICE_STICKER_USAGE_NONE", "none" },
	{ LATTICE_STICKER_USAGE_EMOTICON, "LATTICE_STICKER_USAGE_EMOTICON", "emoticon" },
	{ LATTICE_STICKER_USAGE_STICKER, "LATTICE_STICKER_USAGE_STICKER", "sticker" },
	{ 0, NULL, NULL }
};

/**
 * lattice_sticker_usage_get_type:
 *
 * Returns: the #GType of #LatticeStickerUsage
 */
GType
lattice_sticker_usage_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_flags_register_static(g_intern_static_string("LatticeStickerUsage"),
		                                               usage_values));
	return (GType)id;
}

/**
 * LatticeSticker:
 *
 * One image of a pack: its shortcode, alt text, where the image is and
 * what it is.
 */
struct _LatticeSticker
{
	GObject              parent_instance;

	gchar               *shortcode;
	gchar               *body;
	gchar               *path;
	gchar               *url;
	gchar               *mimetype;
	gint                 width;
	gint                 height;
	gint64               size;
	LatticeStickerUsage  usage;
	gchar               *pack_id;
};

G_DEFINE_FINAL_TYPE(LatticeSticker, lattice_sticker, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_SHORTCODE,
	PROP_BODY,
	PROP_PATH,
	PROP_URL,
	PROP_MIMETYPE,
	PROP_USAGE,
	PROP_PACK_ID,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static void
lattice_sticker_finalize(
	GObject *object
){
	LatticeSticker *self;

	self = LATTICE_STICKER(object);
	g_free(self->shortcode);
	g_free(self->body);
	g_free(self->path);
	g_free(self->url);
	g_free(self->mimetype);
	g_free(self->pack_id);
	G_OBJECT_CLASS(lattice_sticker_parent_class)->finalize(object);
}

static void
lattice_sticker_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeSticker *self;

	self = LATTICE_STICKER(object);
	switch (prop_id)
	{
	case PROP_SHORTCODE:
		g_value_set_string(value, self->shortcode);
		break;
	case PROP_BODY:
		g_value_set_string(value, self->body);
		break;
	case PROP_PATH:
		g_value_set_string(value, self->path);
		break;
	case PROP_URL:
		g_value_set_string(value, self->url);
		break;
	case PROP_MIMETYPE:
		g_value_set_string(value, self->mimetype);
		break;
	case PROP_USAGE:
		g_value_set_flags(value, self->usage);
		break;
	case PROP_PACK_ID:
		g_value_set_string(value, self->pack_id);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_sticker_class_init(
	LatticeStickerClass *klass
){
	GObjectClass *object_class;

	object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = lattice_sticker_finalize;
	object_class->get_property = lattice_sticker_get_property;

	/**
	 * LatticeSticker:shortcode:
	 *
	 * The shortcode, without colons (`blep` for `:blep:`).
	 */
	props[PROP_SHORTCODE] = g_param_spec_string("shortcode", NULL, NULL, NULL,
	                                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:body:
	 *
	 * The alt text sent with the sticker.
	 */
	props[PROP_BODY] = g_param_spec_string("body", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:path:
	 *
	 * The local image file, for local packs; %NULL otherwise.
	 */
	props[PROP_PATH] = g_param_spec_string("path", NULL, NULL, NULL,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:url:
	 *
	 * The `mxc://` URI, for uploaded images; %NULL otherwise.
	 */
	props[PROP_URL] = g_param_spec_string("url", NULL, NULL, NULL,
	                                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:mimetype:
	 *
	 * The image type, from its magic bytes or the pack's `info`.
	 */
	props[PROP_MIMETYPE] = g_param_spec_string("mimetype", NULL, NULL, NULL,
	                                           G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:usage:
	 *
	 * The image's own usage; %LATTICE_STICKER_USAGE_NONE inherits the pack's.
	 */
	props[PROP_USAGE] = g_param_spec_flags("usage", NULL, NULL, LATTICE_TYPE_STICKER_USAGE,
	                                       LATTICE_STICKER_USAGE_NONE,
	                                       G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * LatticeSticker:pack-id:
	 *
	 * The id of the pack holding the sticker, once added to one.
	 */
	props[PROP_PACK_ID] = g_param_spec_string("pack-id", NULL, NULL, NULL,
	                                          G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_sticker_init(
	LatticeSticker *self
){
	(void)self;
}

/* ── validation ──────────────────────────────────────────────────────── */

/**
 * lattice_sticker_validate_shortcode:
 * @shortcode: a shortcode, without colons
 * @error: return location for a #GError
 *
 * A shortcode is 1 to %LATTICE_STICKER_SHORTCODE_MAX bytes of ASCII
 * letters, digits, `_`, `-`, `+` and `.`: no colons, whitespace or markup,
 * so it is safe in `:shortcode:` completion, file names and YAML.
 *
 * Returns: %TRUE if @shortcode is valid
 */
gboolean
lattice_sticker_validate_shortcode(
	const gchar  *shortcode,
	GError      **error
){
	gsize len;
	gsize i;

	len = shortcode != NULL ? strlen(shortcode) : 0;
	if (len == 0 || len > LATTICE_STICKER_SHORTCODE_MAX)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "shortcode must be 1 to %d characters",
		            LATTICE_STICKER_SHORTCODE_MAX);
		return FALSE;
	}
	for (i = 0; i < len; i++)
	{
		gchar c = shortcode[i];

		if (!g_ascii_isalnum(c) && c != '_' && c != '-' && c != '+' && c != '.')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
			            "shortcode may only contain letters, digits, '_', '-', '+' and '.'");
			return FALSE;
		}
	}
	return TRUE;
}

/**
 * lattice_sticker_suggest_shortcode:
 * @filename: (type filename): a picture's file name or path
 *
 * A name for an emoji or sticker made of that file: "Party Parrot (1).gif"
 * is `party_parrot_1`.  Always valid (lattice_sticker_validate_shortcode()):
 * a name with nothing usable in it gives `emoji`.
 *
 * Returns: (transfer full): a shortcode, without colons
 *
 * Since: 0.67.0
 */
gchar *
lattice_sticker_suggest_shortcode(
	const gchar *filename
){
	g_autofree gchar *base = NULL;
	GString *out;
	const gchar *end;
	const gchar *p;

	g_return_val_if_fail(filename != NULL, NULL);
	base = g_path_get_basename(filename);
	end = strrchr(base, '.');
	if (end == NULL || end == base)
		end = base + strlen(base);
	out = g_string_new(NULL);
	for (p = base; p < end && out->len < 32; p++)
	{
		if (g_ascii_isalnum(*p) || *p == '-' || *p == '+')
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (out->len > 0 && out->str[out->len - 1] != '_')
			g_string_append_c(out, '_');
	}
	while (out->len > 0 && out->str[out->len - 1] == '_')
		g_string_truncate(out, out->len - 1);
	if (out->len == 0)
		g_string_append(out, "emoji");
	return g_string_free(out, FALSE);
}

/**
 * lattice_sticker_validate_mxc_uri:
 * @uri: a URI
 * @error: return location for a #GError
 *
 * Accepts `mxc://<server-name>/<media-id>` only: the server name is
 * printable ASCII without `/`, the media id `[A-Za-z0-9_-]`.  Every other
 * scheme (`http`, `https`, `file`, ...) is refused: images from packs are
 * fetched only through matrix-glib's authenticated media path.
 *
 * Returns: %TRUE if @uri is a valid `mxc://` URI
 */
gboolean
lattice_sticker_validate_mxc_uri(
	const gchar  *uri,
	GError      **error
){
	const gchar *server;
	const gchar *slash;
	const gchar *p;

	if (uri == NULL || !g_str_has_prefix(uri, "mxc://") || strlen(uri) > 512)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "only mxc:// image URIs are accepted");
		return FALSE;
	}
	server = uri + strlen("mxc://");
	slash = strchr(server, '/');
	if (slash == NULL || slash == server || slash[1] == '\0')
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "malformed mxc:// URI");
		return FALSE;
	}
	for (p = server; p < slash; p++)
	{
		if ((guchar)*p <= 0x20 || (guchar)*p >= 0x7f || *p == '?' || *p == '#' || *p == '@')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "malformed mxc:// server name");
			return FALSE;
		}
	}
	for (p = slash + 1; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-')
		{
			g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "malformed mxc:// media id");
			return FALSE;
		}
	}
	return TRUE;
}

/* ── image probing ───────────────────────────────────────────────────── */

static guint32
be16(
	const guint8 *p
){
	return ((guint32)p[0] << 8) | p[1];
}

static guint32
be32(
	const guint8 *p
){
	return ((guint32)p[0] << 24) | ((guint32)p[1] << 16) | ((guint32)p[2] << 8) | p[3];
}

static guint32
le16(
	const guint8 *p
){
	return ((guint32)p[1] << 8) | p[0];
}

static guint32
le24(
	const guint8 *p
){
	return ((guint32)p[2] << 16) | ((guint32)p[1] << 8) | p[0];
}

/*
 * jpeg_size:
 *
 * Walks JPEG markers to the first start-of-frame and reads its size.
 * Every read is bounds-checked against @len.
 */
static gboolean
jpeg_size(
	const guint8 *data,
	gsize         len,
	guint32      *w,
	guint32      *h
){
	gsize pos;

	pos = 2;
	while (pos + 4 <= len)
	{
		guint8 marker;
		guint32 seglen;

		if (data[pos] != 0xFF)
			return FALSE;
		marker = data[pos + 1];
		if (marker == 0xFF)
		{
			pos++;
			continue;
		}
		/* standalone markers carry no length */
		if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD7))
		{
			pos += 2;
			continue;
		}
		seglen = be16(data + pos + 2);
		if (seglen < 2)
			return FALSE;
		if (marker >= 0xC0 && marker <= 0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC)
		{
			if (pos + 9 > len)
				return FALSE;
			*h = be16(data + pos + 5);
			*w = be16(data + pos + 7);
			return TRUE;
		}
		pos += 2 + seglen;
	}
	return FALSE;
}

/**
 * lattice_sticker_probe_image_data:
 * @data: (array length=length): the image's bytes
 * @length: how many
 * @mimetype: (out) (optional) (transfer full): `image/png`, `image/jpeg`,
 *   `image/gif` or `image/webp`
 * @width: (out) (optional): the declared width
 * @height: (out) (optional): the declared height
 * @error: return location for a #GError
 *
 * Identifies an image by its magic bytes and reads its declared size from
 * the header, without decoding it.  Anything but PNG, JPEG, GIF and WebP,
 * a truncated header, a zero dimension or one past
 * %LATTICE_STICKER_MAX_DIMENSION is refused with %LATTICE_ERROR_FAILED.
 *
 * Returns: %TRUE if @data is an acceptable image
 */
gboolean
lattice_sticker_probe_image_data(
	const guint8  *data,
	gsize          length,
	gchar        **mimetype,
	gint          *width,
	gint          *height,
	GError       **error
){
	static const guint8 png_magic[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
	const gchar *type;
	guint32 w;
	guint32 h;

	type = NULL;
	w = 0;
	h = 0;
	if (data != NULL && length >= 24 && memcmp(data, png_magic, 8) == 0 && memcmp(data + 12, "IHDR", 4) == 0)
	{
		type = "image/png";
		w = be32(data + 16);
		h = be32(data + 20);
	}
	else if (data != NULL && length >= 4 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
	{
		type = "image/jpeg";
		if (!jpeg_size(data, length, &w, &h))
			type = NULL;
	}
	else if (data != NULL && length >= 10 &&
	         (memcmp(data, "GIF87a", 6) == 0 || memcmp(data, "GIF89a", 6) == 0))
	{
		type = "image/gif";
		w = le16(data + 6);
		h = le16(data + 8);
	}
	else if (data != NULL && length >= 30 && memcmp(data, "RIFF", 4) == 0 && memcmp(data + 8, "WEBP", 4) == 0)
	{
		type = "image/webp";
		if (memcmp(data + 12, "VP8 ", 4) == 0)
		{
			w = le16(data + 26) & 0x3FFF;
			h = le16(data + 28) & 0x3FFF;
		}
		else if (memcmp(data + 12, "VP8L", 4) == 0 && data[20] == 0x2F)
		{
			w = 1 + (data[21] | ((guint32)(data[22] & 0x3F) << 8));
			h = 1 + ((guint32)(data[22] >> 6) | ((guint32)data[23] << 2) | ((guint32)(data[24] & 0x0F) << 10));
		}
		else if (memcmp(data + 12, "VP8X", 4) == 0)
		{
			w = 1 + le24(data + 24);
			h = 1 + le24(data + 27);
		}
		else
			type = NULL;
	}

	if (type == NULL)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "not a PNG, JPEG, GIF or WebP image");
		return FALSE;
	}
	if (w == 0 || h == 0 || w > LATTICE_STICKER_MAX_DIMENSION || h > LATTICE_STICKER_MAX_DIMENSION)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "image dimensions %ux%u are out of range",
		            (guint)w, (guint)h);
		return FALSE;
	}
	if (mimetype != NULL)
		*mimetype = g_strdup(type);
	if (width != NULL)
		*width = (gint)w;
	if (height != NULL)
		*height = (gint)h;
	return TRUE;
}

/**
 * lattice_sticker_probe_image:
 * @path: an image file
 * @max_bytes: the size cap (`stickers.max_size_kb` in bytes)
 * @mimetype: (out) (optional) (transfer full): the image type
 * @width: (out) (optional): the declared width
 * @height: (out) (optional): the declared height
 * @size: (out) (optional): the file size in bytes
 * @error: return location for a #GError
 *
 * lattice_sticker_probe_image_data() for a file, refused before reading
 * when it is not a regular file or is larger than @max_bytes.
 *
 * Returns: %TRUE if @path is an acceptable image
 */
gboolean
lattice_sticker_probe_image(
	const gchar  *path,
	gint64        max_bytes,
	gchar       **mimetype,
	gint         *width,
	gint         *height,
	gint64       *size,
	GError      **error
){
	g_autofree gchar *data = NULL;
	g_autoptr(GError) local = NULL;
	GStatBuf st;
	gsize len;

	g_return_val_if_fail(path != NULL, FALSE);

	if (g_stat(path, &st) != 0 || !S_ISREG(st.st_mode))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s is not a regular file", path);
		return FALSE;
	}
	if ((gint64)st.st_size > max_bytes)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED,
		            "%s is larger than %" G_GINT64_FORMAT " KiB", path, max_bytes / 1024);
		return FALSE;
	}
	if (!g_file_get_contents(path, &data, &len, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_IO, "%s", local->message);
		return FALSE;
	}
	if ((gint64)len > max_bytes)
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s grew past the size cap", path);
		return FALSE;
	}
	if (!lattice_sticker_probe_image_data((const guint8 *)data, len, mimetype, width, height, &local))
	{
		g_set_error(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s: %s", path, local->message);
		return FALSE;
	}
	if (size != NULL)
		*size = (gint64)len;
	return TRUE;
}

/* ── construction and accessors ──────────────────────────────────────── */

/**
 * lattice_sticker_new:
 * @shortcode: the shortcode (see lattice_sticker_validate_shortcode())
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a new sticker without an image yet
 */
LatticeSticker *
lattice_sticker_new(
	const gchar  *shortcode,
	GError      **error
){
	LatticeSticker *self;

	if (!lattice_sticker_validate_shortcode(shortcode, error))
		return NULL;
	self = g_object_new(LATTICE_TYPE_STICKER, NULL);
	self->shortcode = g_strdup(shortcode);
	self->body = g_strdup(shortcode);
	return self;
}

/**
 * lattice_sticker_new_received:
 * @path: the file @data is in, which the sticker is sent from
 * @data: the picture
 * @error: return location for a #GError
 *
 * A sticker of a picture that another program handed over, such as an
 * Android keyboard's.  Those send stickers, GIFs and whole photos the same
 * way: a PNG, GIF or WebP of at most
 * %LATTICE_STICKER_RECEIVED_MAX_DIMENSION a side is a sticker, anything
 * else is refused with %LATTICE_ERROR_FAILED and is better attached, where
 * the user sees it before it goes.  Reads no file.
 *
 * Returns: (transfer full) (nullable): the sticker
 *
 * Since: 0.66.0
 */
LatticeSticker *
lattice_sticker_new_received(
	const gchar  *path,
	GBytes       *data,
	GError      **error
){
	g_autoptr(LatticeSticker) self = NULL;
	g_autofree gchar *mimetype = NULL;
	gint width;
	gint height;
	gsize size;
	const guint8 *bytes;

	g_return_val_if_fail(path != NULL, NULL);
	g_return_val_if_fail(data != NULL, NULL);
	bytes = g_bytes_get_data(data, &size);
	if (!lattice_sticker_probe_image_data(bytes, size, &mimetype, &width, &height, error))
		return NULL;
	if (g_strcmp0(mimetype, "image/jpeg") == 0 || MAX(width, height) > LATTICE_STICKER_RECEIVED_MAX_DIMENSION)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "a picture, not a sticker");
		return NULL;
	}
	self = lattice_sticker_new("sticker", error);
	if (self == NULL)
		return NULL;
	lattice_sticker_set_path(self, path);
	lattice_sticker_set_info(self, mimetype, width, height, (gint64)size);
	return g_steal_pointer(&self);
}

/**
 * lattice_sticker_get_shortcode:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none): the shortcode
 */
const gchar *
lattice_sticker_get_shortcode(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->shortcode;
}

/**
 * lattice_sticker_get_body:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none): the alt text (the shortcode by default)
 */
const gchar *
lattice_sticker_get_body(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->body;
}

/**
 * lattice_sticker_set_body:
 * @self: a #LatticeSticker
 * @body: (nullable): alt text; %NULL or empty restores the shortcode.
 *   Invalid UTF-8 is repaired and the text capped at 1024 bytes.
 */
void
lattice_sticker_set_body(
	LatticeSticker *self,
	const gchar    *body
){
	gchar *valid;

	g_return_if_fail(LATTICE_IS_STICKER(self));
	g_free(self->body);
	if (body == NULL || *body == '\0')
	{
		self->body = g_strdup(self->shortcode);
		return;
	}
	valid = g_utf8_make_valid(body, -1);
	if (strlen(valid) > 1024)
		*g_utf8_find_prev_char(valid, valid + 1024) = '\0';
	self->body = valid;
}

/**
 * lattice_sticker_get_path:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none) (nullable): the local image file
 */
const gchar *
lattice_sticker_get_path(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->path;
}

/**
 * lattice_sticker_set_path:
 * @self: a #LatticeSticker
 * @path: (nullable): a local image file already validated by its pack
 */
void
lattice_sticker_set_path(
	LatticeSticker *self,
	const gchar    *path
){
	g_return_if_fail(LATTICE_IS_STICKER(self));
	g_free(self->path);
	self->path = g_strdup(path);
}

/**
 * lattice_sticker_get_url:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none) (nullable): the `mxc://` URI
 */
const gchar *
lattice_sticker_get_url(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->url;
}

/**
 * lattice_sticker_set_url:
 * @self: a #LatticeSticker
 * @url: (nullable): an `mxc://` URI, or %NULL to clear it
 * @error: return location for a #GError
 *
 * Returns: %TRUE if @url was accepted (see
 *   lattice_sticker_validate_mxc_uri())
 */
gboolean
lattice_sticker_set_url(
	LatticeSticker  *self,
	const gchar     *url,
	GError         **error
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), FALSE);
	if (url != NULL && !lattice_sticker_validate_mxc_uri(url, error))
		return FALSE;
	g_free(self->url);
	self->url = g_strdup(url);
	return TRUE;
}

/**
 * lattice_sticker_get_mimetype:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none) (nullable): the image type
 */
const gchar *
lattice_sticker_get_mimetype(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->mimetype;
}

/**
 * lattice_sticker_get_width:
 * @self: a #LatticeSticker
 *
 * Returns: the width in pixels, 0 when unknown
 */
gint
lattice_sticker_get_width(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), 0);
	return self->width;
}

/**
 * lattice_sticker_get_height:
 * @self: a #LatticeSticker
 *
 * Returns: the height in pixels, 0 when unknown
 */
gint
lattice_sticker_get_height(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), 0);
	return self->height;
}

/**
 * lattice_sticker_get_size:
 * @self: a #LatticeSticker
 *
 * Returns: the image size in bytes, 0 when unknown
 */
gint64
lattice_sticker_get_size(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), 0);
	return self->size;
}

/**
 * lattice_sticker_set_info:
 * @self: a #LatticeSticker
 * @mimetype: (nullable): an image mimetype (only image types are kept)
 * @width: the width, clamped to 0..%LATTICE_STICKER_MAX_DIMENSION
 * @height: the height, clamped likewise
 * @size: the size in bytes (negative values become 0)
 *
 * Sets the MSC2545 `info` of the image.
 */
void
lattice_sticker_set_info(
	LatticeSticker *self,
	const gchar    *mimetype,
	gint            width,
	gint            height,
	gint64          size
){
	g_return_if_fail(LATTICE_IS_STICKER(self));
	g_free(self->mimetype);
	self->mimetype = mimetype != NULL && g_str_has_prefix(mimetype, "image/") && strlen(mimetype) < 64 ?
	                 g_strdup(mimetype) : NULL;
	self->width = CLAMP(width, 0, LATTICE_STICKER_MAX_DIMENSION);
	self->height = CLAMP(height, 0, LATTICE_STICKER_MAX_DIMENSION);
	self->size = MAX(size, 0);
}

/**
 * lattice_sticker_get_usage:
 * @self: a #LatticeSticker
 *
 * Returns: the image's own usage (%LATTICE_STICKER_USAGE_NONE: the pack's)
 */
LatticeStickerUsage
lattice_sticker_get_usage(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), LATTICE_STICKER_USAGE_NONE);
	return self->usage;
}

/**
 * lattice_sticker_set_usage:
 * @self: a #LatticeSticker
 * @usage: the image's own usage
 */
void
lattice_sticker_set_usage(
	LatticeSticker      *self,
	LatticeStickerUsage  usage
){
	g_return_if_fail(LATTICE_IS_STICKER(self));
	self->usage = usage & (LATTICE_STICKER_USAGE_EMOTICON | LATTICE_STICKER_USAGE_STICKER);
}

/**
 * lattice_sticker_get_pack_id:
 * @self: a #LatticeSticker
 *
 * Returns: (transfer none) (nullable): the id of the pack holding it
 */
const gchar *
lattice_sticker_get_pack_id(
	LatticeSticker *self
){
	g_return_val_if_fail(LATTICE_IS_STICKER(self), NULL);
	return self->pack_id;
}

void
lattice_sticker_set_pack_id(
	LatticeSticker *self,
	const gchar    *pack_id
){
	g_free(self->pack_id);
	self->pack_id = g_strdup(pack_id);
}
