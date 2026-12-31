/* lattice-animation.c - animated images (GIF, animated WebP, APNG) decoded for display
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * lattice_media_decode_image() keeps the first frame of an image; this
 * file keeps all of them, for frontends that can play them (GTK's
 * timeline and viewer).  An animated image is a stranger's data, so:
 *
 *   - the input is bounded before anything parses it
 *     (LATTICE_MEDIA_MAX_DECODE_BYTES) and its type is sniffed from magic
 *     bytes (GIF, WebP, PNG, JPEG; anything else is refused);
 *   - decoding is glycin's (GLYCIN=1): its loaders run in a sandboxed
 *     process, not in lattice.  On Android, where there is no glycin, it is
 *     the system's AImageDecoder (GIF and WebP), in lattice's own process,
 *     which Android keeps apart from everything else.  On macOS it is the
 *     system's ImageIO, in a sandboxed process (lattice-animation-darwin.c);
 *   - the source size is checked from the header before any frame is
 *     decoded (LATTICE_MEDIA_MAX_DIMENSION, LATTICE_MEDIA_MAX_DECODE_PIXELS);
 *   - every frame is scaled down here to the size it is drawn at (glycin's
 *     own scaling is only a hint most loaders ignore), and the frames kept
 *     are bounded in number (LATTICE_ANIMATION_MAX_FRAMES) and in decoded
 *     bytes (LATTICE_ANIMATION_MAX_BYTES): an image over either is refused
 *     whole, never shown cut short;
 *   - frame delays below LATTICE_ANIMATION_MIN_DELAY_MS are raised to it.
 *
 * Decoding is CPU work: frontends use lattice_media_decode_animation_async(),
 * which runs on a worker thread.  `ui.gif_autoplay` (how the timeline plays
 * them) is decided here too, by lattice_media_gif_autoplay_effective(), so
 * every frontend reads the same answer.
 */

#include "lattice.h"
#include "media/lattice-media-private.h"

#ifdef LATTICE_HAVE_GLYCIN
#include <glycin.h>
#endif
#ifdef __ANDROID__
#include <android/bitmap.h>
#include <android/imagedecoder.h>
#endif

/* something here decodes frames */
#if defined(LATTICE_HAVE_GLYCIN) || defined(__ANDROID__) || defined(LATTICE_HAVE_IMAGEIO)
#define HAVE_FRAMES (1)
#endif

#include <string.h>

/* ── the enum ────────────────────────────────────────────────────────── */

static const GEnumValue gif_autoplay_values[] = {
	{ LATTICE_GIF_AUTOPLAY_ALWAYS, "LATTICE_GIF_AUTOPLAY_ALWAYS", "always" },
	{ LATTICE_GIF_AUTOPLAY_HOVER, "LATTICE_GIF_AUTOPLAY_HOVER", "hover" },
	{ LATTICE_GIF_AUTOPLAY_CLICK, "LATTICE_GIF_AUTOPLAY_CLICK", "click" },
	{ LATTICE_GIF_AUTOPLAY_NEVER, "LATTICE_GIF_AUTOPLAY_NEVER", "never" },
	{ 0, NULL, NULL }
};

/**
 * lattice_gif_autoplay_get_type:
 *
 * Returns: the #GType of #LatticeGifAutoplay
 */
GType
lattice_gif_autoplay_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
		g_once_init_leave(&type_id, g_enum_register_static(g_intern_static_string("LatticeGifAutoplay"),
		                                                  gif_autoplay_values));
	return type_id;
}

/* ── LatticeAnimation ────────────────────────────────────────────────── */

/**
 * LatticeAnimation:
 *
 * The frames of a decoded image, ready to draw: every frame is the same
 * size (lattice_animation_get_width() x lattice_animation_get_height()),
 * RGBA with 8 bits per channel, not premultiplied, rows of width x 4
 * bytes, the format lattice_media_decode_image() returns.  A still image
 * is an animation of one frame.  Immutable once decoded, so it may be
 * shared between threads and widgets.
 */
struct _LatticeAnimation
{
	GObject    parent_instance;

	guint      width;
	guint      height;
	GPtrArray *frames;     /* GBytes, RGBA */
	GArray    *delays;     /* guint, milliseconds */
};

G_DEFINE_FINAL_TYPE(LatticeAnimation, lattice_animation, G_TYPE_OBJECT)

static void
lattice_animation_finalize(
	GObject *object
){
	LatticeAnimation *self = LATTICE_ANIMATION(object);

	g_clear_pointer(&self->frames, g_ptr_array_unref);
	g_clear_pointer(&self->delays, g_array_unref);
	G_OBJECT_CLASS(lattice_animation_parent_class)->finalize(object);
}

static void
lattice_animation_class_init(
	LatticeAnimationClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_animation_finalize;
}

static void
lattice_animation_init(
	LatticeAnimation *self
){
	self->frames = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	self->delays = g_array_new(FALSE, TRUE, sizeof(guint));
}

/**
 * lattice_animation_get_n_frames:
 * @self: a #LatticeAnimation
 *
 * Returns: how many frames it has (1 for a still image)
 */
guint
lattice_animation_get_n_frames(
	LatticeAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), 0);
	return self->frames->len;
}

/**
 * lattice_animation_get_width:
 * @self: a #LatticeAnimation
 *
 * Returns: the width of every frame, in pixels
 */
guint
lattice_animation_get_width(
	LatticeAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), 0);
	return self->width;
}

/**
 * lattice_animation_get_height:
 * @self: a #LatticeAnimation
 *
 * Returns: the height of every frame, in pixels
 */
guint
lattice_animation_get_height(
	LatticeAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), 0);
	return self->height;
}

/**
 * lattice_animation_get_frame:
 * @self: a #LatticeAnimation
 * @index: the frame, from 0
 *
 * Returns: (transfer none) (nullable): the frame's pixels (RGBA, not
 *   premultiplied, rows of width x 4 bytes), or %NULL past the last frame
 */
GBytes *
lattice_animation_get_frame(
	LatticeAnimation *self,
	guint             index
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), NULL);
	if (index >= self->frames->len)
		return NULL;
	return g_ptr_array_index(self->frames, index);
}

/**
 * lattice_animation_get_delay_ms:
 * @self: a #LatticeAnimation
 * @index: the frame, from 0
 *
 * Returns: how long the frame is shown, in milliseconds (at least
 *   %LATTICE_ANIMATION_MIN_DELAY_MS for an animated image; 0 for a still
 *   image or past the last frame)
 */
guint
lattice_animation_get_delay_ms(
	LatticeAnimation *self,
	guint             index
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), 0);
	if (index >= self->delays->len)
		return 0;
	return g_array_index(self->delays, guint, index);
}

/**
 * lattice_animation_get_duration_ms:
 * @self: a #LatticeAnimation
 *
 * Returns: one loop's length, in milliseconds (0 for a still image)
 */
guint64
lattice_animation_get_duration_ms(
	LatticeAnimation *self
){
	guint64 total;
	guint i;

	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), 0);
	total = 0;
	for (i = 0; i < self->delays->len; i++)
		total += g_array_index(self->delays, guint, i);
	return total;
}

/**
 * lattice_animation_is_animated:
 * @self: a #LatticeAnimation
 *
 * Returns: %TRUE when it has more than one frame
 */
gboolean
lattice_animation_is_animated(
	LatticeAnimation *self
){
	g_return_val_if_fail(LATTICE_IS_ANIMATION(self), FALSE);
	return self->frames->len > 1;
}

/* ── capability and type checks ──────────────────────────────────────── */

/**
 * lattice_media_run_loader:
 * @argc: the number of arguments
 * @argv: (array length=argc): the program's arguments, its name first
 * @status: (out): what the program exits with, when this returns %TRUE
 *
 * For a program's main(), before anything else.  On macOS animated images
 * are decoded in a sandboxed process of their own, and that process is the
 * same program, started with an argument for this function: it then
 * decodes one image, and the program has nothing more to do.  In an
 * ordinary start this remembers which program to run.  One that never
 * calls it shows the first frame of an animation on macOS.  Elsewhere it
 * does nothing.
 *
 * Returns: %TRUE when this process was a loader: return @status
 */
gboolean
lattice_media_run_loader(
	gint    argc,
	gchar **argv,
	gint   *status
){
	g_return_val_if_fail(argc == 0 || argv != NULL, FALSE);
	g_return_val_if_fail(status != NULL, FALSE);
	*status = 0;
#ifdef LATTICE_HAVE_IMAGEIO
	return lattice_image_loader_main(argc, argv, status);
#else
	return FALSE;
#endif
}

/**
 * lattice_media_can_decode_animation:
 *
 * Whether this build decodes animated images (glycin, `GLYCIN=1`,
 * Android's own decoder, or macOS's in a program that called
 * lattice_media_run_loader()).
 * Without it lattice_media_decode_animation() fails with
 * %LATTICE_ERROR_NOT_SUPPORTED and frontends show the first frame
 * (lattice_media_decode_image()).
 *
 * Returns: %TRUE when animations can be decoded
 */
gboolean
lattice_media_can_decode_animation(void)
{
#if defined(LATTICE_HAVE_IMAGEIO)
	return lattice_image_loader_available();
#elif defined(HAVE_FRAMES)
	return TRUE;
#else
	return FALSE;
#endif
}

/**
 * lattice_media_can_animate_in_room:
 * @config: (nullable): the configuration (%NULL: the defaults)
 * @encrypted: whether the room is end-to-end encrypted; %TRUE when that
 *   is not known
 *
 * Whether a frontend may decode the frames of an animated image shown in
 * such a room: it asks this before lattice_media_decode_animation_async(),
 * and shows the first frame when the answer is no.  On macOS
 * `media.macos.animate_unencrypted` and `media.macos.animate_encrypted`
 * (off by default) decide; elsewhere every build that can, may.
 *
 * Returns: %TRUE when animations play there
 */
gboolean
lattice_media_can_animate_in_room(
	LatticeConfig *config,
	gboolean       encrypted
){
	g_return_val_if_fail(config == NULL || LATTICE_IS_CONFIG(config), FALSE);
	if (!lattice_media_can_decode_animation())
		return FALSE;
#ifdef LATTICE_HAVE_IMAGEIO
	if (config == NULL)
		return !encrypted;
	return lattice_config_get_boolean(config, encrypted ? "media.macos.animate_encrypted"
	                                                    : "media.macos.animate_unencrypted");
#else
	return TRUE;
#endif
}

/**
 * lattice_media_is_animatable_mime:
 * @mimetype: (nullable): a media type, as an event's `info.mimetype` says
 *
 * Whether the timeline should treat an image of this type as a possible
 * animation: `image/gif`, `image/apng` and `image/webp`.  Those are
 * fetched as the original (a server thumbnail is a still), within
 * media.auto_download_max_mb, and decoded frame by frame; a still one
 * decodes as one frame and is shown as a still.  WebP is included because
 * GIF services (and the gif-search plugin) send most of their GIFs as
 * animated WebP.  PNG stays out: almost every PNG is a screenshot, and an
 * APNG is sent as `image/apng`.  The image viewer, which loads the
 * original anyway, plays any animated image.  The claim comes from the
 * sender; the bytes are sniffed again before they are decoded.
 *
 * Returns: %TRUE for a type sent as an animation
 */
gboolean
lattice_media_is_animatable_mime(
	const gchar *mimetype
){
	if (mimetype == NULL)
		return FALSE;
	return g_ascii_strcasecmp(mimetype, "image/gif") == 0 || g_ascii_strcasecmp(mimetype, "image/apng") == 0 ||
	       g_ascii_strcasecmp(mimetype, "image/webp") == 0;
}

/* ── decoding ────────────────────────────────────────────────────────── */

#ifdef LATTICE_HAVE_GLYCIN
/*
 * Scales one RGBA frame (rows of src_stride bytes) down to dst_w x dst_h
 * with a box filter: each output pixel is the alpha-weighted average of
 * the source pixels it covers, so transparent edges do not darken.  The
 * caller guarantees dst <= src in both directions.
 */
static GBytes *
scale_frame(
	const guint8 *src,
	gsize         src_stride,
	guint         src_w,
	guint         src_h,
	guint         dst_w,
	guint         dst_h
){
	guint8 *out;
	guint dx;
	guint dy;

	if (dst_w == src_w && dst_h == src_h)
	{
		guint y;

		out = g_malloc((gsize)dst_w * dst_h * 4);
		for (y = 0; y < src_h; y++)
			memcpy(out + (gsize)y * dst_w * 4, src + (gsize)y * src_stride, (gsize)src_w * 4);
		return g_bytes_new_take(out, (gsize)dst_w * dst_h * 4);
	}
	out = g_malloc((gsize)dst_w * dst_h * 4);
	for (dy = 0; dy < dst_h; dy++)
	{
		guint y0 = (guint)(((guint64)dy * src_h) / dst_h);
		guint y1 = (guint)(((guint64)(dy + 1) * src_h) / dst_h);

		if (y1 <= y0)
			y1 = y0 + 1;
		for (dx = 0; dx < dst_w; dx++)
		{
			guint x0 = (guint)(((guint64)dx * src_w) / dst_w);
			guint x1 = (guint)(((guint64)(dx + 1) * src_w) / dst_w);
			guint64 sum_r = 0;
			guint64 sum_g = 0;
			guint64 sum_b = 0;
			guint64 sum_a = 0;
			guint64 count;
			guint8 *o;
			guint x;
			guint y;

			if (x1 <= x0)
				x1 = x0 + 1;
			for (y = y0; y < y1; y++)
			{
				const guint8 *p = src + (gsize)y * src_stride + (gsize)x0 * 4;

				for (x = x0; x < x1; x++, p += 4)
				{
					sum_r += (guint64)p[0] * p[3];
					sum_g += (guint64)p[1] * p[3];
					sum_b += (guint64)p[2] * p[3];
					sum_a += p[3];
				}
			}
			count = (guint64)(x1 - x0) * (y1 - y0);
			o = out + ((gsize)dy * dst_w + dx) * 4;
			if (sum_a == 0)
			{
				o[0] = 0;
				o[1] = 0;
				o[2] = 0;
				o[3] = 0;
			}
			else
			{
				o[0] = (guint8)(sum_r / sum_a);
				o[1] = (guint8)(sum_g / sum_a);
				o[2] = (guint8)(sum_b / sum_a);
				o[3] = (guint8)(sum_a / count);
			}
		}
	}
	return g_bytes_new_take(out, (gsize)dst_w * dst_h * 4);
}

/* how many times a load is tried when the loader process died under it,
 * and the first wait before another try (doubled each time: 25 ms to
 * 800 ms, about 1.5 s in all), so glycin has noticed the dead process */
#define LOADER_ATTEMPTS (6)
#define LOADER_RETRY_US (25000)

/*
 * Whether a load failed because the loader process went away (glycin
 * reports its D-Bus connection's i/o error), not because of the image.
 * glycin keeps loader processes for reuse; one a hostile image has just
 * killed (one asking for a giant canvas, say) fails the next requests
 * sent to it although those images are fine.  glycin has no error code
 * of its own for this, so the transport's name in the message is what
 * tells it apart; at worst a load is not retried.
 */
static gboolean
loader_died(
	const GError *error
){
	return g_error_matches(error, GLY_LOADER_ERROR, GLY_LOADER_ERROR_FAILED) && error->message != NULL &&
	       strstr(error->message, "zbus.Error") != NULL;
}

/*
 * Opens the image in a glycin loader (its own sandboxed process); *died
 * says the loader process went away under it (loader_died()).  glycin's
 * message is never passed on: it may quote the loader.
 */
static GlyImage *
load_image(
	GBytes     *data,
	GlyLoader **out_loader,
	gboolean   *died,
	GError    **error
){
	g_autoptr(GlyLoader) loader = NULL;
	g_autoptr(GError) load_error = NULL;
	GlyImage *image;

	loader = gly_loader_new_for_bytes(data);
	gly_loader_set_accepted_memory_formats(loader, GLY_MEMORY_SELECTION_R8G8B8A8);
	image = gly_loader_load(loader, &load_error);
	if (image == NULL)
	{
		*died = loader_died(load_error);
		if (g_error_matches(load_error, GLY_LOADER_ERROR, GLY_LOADER_ERROR_UNKNOWN_IMAGE_FORMAT))
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                    "this computer has no decoder for this kind of picture");
		else
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
		return NULL;
	}
	*out_loader = g_steal_pointer(&loader);
	return image;
}

#endif

#ifdef HAVE_FRAMES
/* Whether a decode should stop: the caller cancelled it. */
static gboolean
cancellable_is_cancelled(
	GCancellable  *cancellable,
	GError       **error
){
	return cancellable != NULL && g_cancellable_set_error_if_cancelled(cancellable, error);
}

/* Fits w x h inside max_w x max_h, keeping the aspect ratio; never grows. */
static void
fit_size(
	guint  w,
	guint  h,
	guint  max_w,
	guint  max_h,
	guint *out_w,
	guint *out_h
){
	gdouble scale;

	scale = MIN((gdouble)max_w / w, (gdouble)max_h / h);
	if (scale >= 1.0)
	{
		*out_w = w;
		*out_h = h;
		return;
	}
	*out_w = MAX(1, (guint)(w * scale));
	*out_h = MAX(1, (guint)(h * scale));
}

/* An animation's delays get the floor; a still image keeps 0. */
static void
floor_delays(
	LatticeAnimation *anim
){
	guint i;

	if (anim->frames->len == 1)
	{
		g_array_index(anim->delays, guint, 0) = 0;
		return;
	}
	for (i = 0; i < anim->delays->len; i++)
		if (g_array_index(anim->delays, guint, i) < LATTICE_ANIMATION_MIN_DELAY_MS)
			g_array_index(anim->delays, guint, i) = LATTICE_ANIMATION_MIN_DELAY_MS;
}
#endif

#ifdef __ANDROID__
/* A copy of a canvas of premultiplied pixels, not premultiplied. */
static GBytes *
straight_frame(
	const guint8 *canvas,
	gsize         stride,
	guint         width,
	guint         height
){
	gsize size = (gsize)width * height * 4;
	guint8 *out = g_malloc(size);
	guint8 *o = out;
	guint x;
	guint y;

	for (y = 0; y < height; y++)
	{
		const guint8 *p = canvas + (gsize)y * stride;

		for (x = 0; x < width; x++, p += 4, o += 4)
		{
			guint alpha = p[3];

			if (alpha == 0xff || alpha == 0)
				memcpy(o, p, 4);
			else
			{
				o[0] = (guint8)MIN((p[0] * 255u + alpha / 2) / alpha, 255u);
				o[1] = (guint8)MIN((p[1] * 255u + alpha / 2) / alpha, 255u);
				o[2] = (guint8)MIN((p[2] * 255u + alpha / 2) / alpha, 255u);
				o[3] = (guint8)alpha;
			}
		}
	}
	return g_bytes_new_take(out, size);
}

/*
 * One decode through Android's AImageDecoder (see
 * lattice_media_decode_animation()), with the bounds of decode_glycin().
 * It draws each frame over the one before in the same canvas, so the
 * canvas is kept between frames, and scales while it decodes.  A source
 * of more than @max_pixels is refused; @first_only stops after a frame.
 */
static LatticeAnimation *
decode_android(
	GBytes        *data,
	guint          max_width,
	guint          max_height,
	gint64         max_pixels,
	gboolean       first_only,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autofree guint8 *canvas = NULL;
	AImageDecoder *decoder = NULL;
	AImageDecoderFrameInfo *info = NULL;
	const AImageDecoderHeaderInfo *header;
	const gchar *broken = NULL;
	gint32 src_w;
	gint32 src_h;
	guint dst_w;
	guint dst_h;
	gsize frame_bytes;
	gsize stride;
	int result;

	if (AImageDecoder_createFromBuffer(g_bytes_get_data(data, NULL), g_bytes_get_size(data), &decoder) !=
	    ANDROID_IMAGE_DECODER_SUCCESS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
		return NULL;
	}

	/* the header's size, checked before any frame is decoded */
	header = AImageDecoder_getHeaderInfo(decoder);
	src_w = AImageDecoderHeaderInfo_getWidth(header);
	src_h = AImageDecoderHeaderInfo_getHeight(header);
	if (src_w <= 0 || src_h <= 0 || src_w > LATTICE_MEDIA_MAX_DIMENSION || src_h > LATTICE_MEDIA_MAX_DIMENSION ||
	    (gint64)src_w * (gint64)src_h > max_pixels)
	{
		AImageDecoder_delete(decoder);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the image is too large to show");
		return NULL;
	}
	fit_size((guint)src_w, (guint)src_h, CLAMP(max_width, 1, 4096), CLAMP(max_height, 1, 4096), &dst_w, &dst_h);
	frame_bytes = (gsize)dst_w * dst_h * 4;
	if (AImageDecoder_setAndroidBitmapFormat(decoder, ANDROID_BITMAP_FORMAT_RGBA_8888) !=
	    ANDROID_IMAGE_DECODER_SUCCESS ||
	    AImageDecoder_setTargetSize(decoder, (gint32)dst_w, (gint32)dst_h) != ANDROID_IMAGE_DECODER_SUCCESS)
		broken = "the image could not be read";
	stride = AImageDecoder_getMinimumStride(decoder);
	if (broken == NULL && stride < (gsize)dst_w * 4)
		broken = "the image could not be read";
	if (broken == NULL)
		canvas = g_malloc0(stride * dst_h);
	info = AImageDecoderFrameInfo_create();
	anim = g_object_new(LATTICE_TYPE_ANIMATION, NULL);
	anim->width = dst_w;
	anim->height = dst_h;

	while (broken == NULL)
	{
		gint64 delay_ms = 0;
		guint delay;

		if (cancellable_is_cancelled(cancellable, error))
			goto fail;
		/* the budget, before this frame is kept */
		if (anim->frames->len + 1 > LATTICE_ANIMATION_MAX_FRAMES ||
		    (gint64)frame_bytes * (anim->frames->len + 1) > LATTICE_ANIMATION_MAX_BYTES)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
			                    "the animation has too many frames to show");
			goto fail;
		}
		if (AImageDecoder_decodeImage(decoder, canvas, stride, stride * dst_h) != ANDROID_IMAGE_DECODER_SUCCESS)
		{
			broken = "the image could not be read";
			break;
		}
		g_ptr_array_add(anim->frames, straight_frame(canvas, stride, dst_w, dst_h));
		if (AImageDecoder_getFrameInfo(decoder, info) == ANDROID_IMAGE_DECODER_SUCCESS)
			delay_ms = AImageDecoderFrameInfo_getDuration(info) / G_GINT64_CONSTANT(1000000);
		delay = (guint)CLAMP(delay_ms, 0, (gint64)(G_MAXUINT / 2));
		g_array_append_val(anim->delays, delay);

		if (first_only || !AImageDecoder_isAnimated(decoder))
			break;
		result = AImageDecoder_advanceFrame(decoder);
		if (result == ANDROID_IMAGE_DECODER_FINISHED)
			break;
		if (result != ANDROID_IMAGE_DECODER_SUCCESS)
			broken = "the image could not be read";
	}
	if (broken != NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, broken);
		goto fail;
	}
	AImageDecoderFrameInfo_delete(info);
	AImageDecoder_delete(decoder);
	floor_delays(anim);
	return g_steal_pointer(&anim);

fail:
	AImageDecoderFrameInfo_delete(info);
	AImageDecoder_delete(decoder);
	return NULL;
}

/*
 * lattice_media_decode_still_android:
 *
 * The first frame of @data as tight RGBA rows (not premultiplied), scaled
 * to fit, with the orientation its EXIF asks for.  Every still image goes
 * through here on Android and never through a GdkPixbufLoader: gdk-pixbuf's
 * Android loader (io-android-utils.c, up to at least 2.44) frees its
 * buffer and then reads the image's address and length out of it, so each
 * load reads freed memory and one in some dozens crashed.
 */
GBytes *
lattice_media_decode_still_android(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	gint64   max_pixels,
	guint   *width,
	guint   *height,
	GError **error
){
	g_autoptr(LatticeAnimation) anim = NULL;

	anim = decode_android(data, max_width, max_height, max_pixels, TRUE, NULL, error);
	if (anim == NULL)
		return NULL;
	*width = anim->width;
	*height = anim->height;
	return g_bytes_ref(g_ptr_array_index(anim->frames, 0));
}
#endif

#ifdef LATTICE_HAVE_IMAGEIO
/*
 * One decode through macOS's ImageIO in a process of its own, with the
 * bounds of decode_glycin(): all of them before a frame is decoded, since
 * the header says how many there are.
 */
static LatticeAnimation *
decode_imageio(
	GBytes        *data,
	guint          max_width,
	guint          max_height,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autoptr(LatticeImageLoader) loader = NULL;
	guint src_w = 0;
	guint src_h = 0;
	guint n_frames = 0;
	guint i;

	loader = lattice_image_loader_new(data, cancellable, &src_w, &src_h, &n_frames, error);
	if (loader == NULL)
		return NULL;
	if (src_w == 0 || src_h == 0 || n_frames == 0)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
		return NULL;
	}
	if (src_w > LATTICE_MEDIA_MAX_DIMENSION || src_h > LATTICE_MEDIA_MAX_DIMENSION ||
	    (gint64)src_w * (gint64)src_h > LATTICE_MEDIA_MAX_DECODE_PIXELS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the image is too large to show");
		return NULL;
	}
	anim = g_object_new(LATTICE_TYPE_ANIMATION, NULL);
	fit_size(src_w, src_h, CLAMP(max_width, 1, 4096), CLAMP(max_height, 1, 4096), &anim->width, &anim->height);
	if (n_frames > LATTICE_ANIMATION_MAX_FRAMES ||
	    (gint64)anim->width * anim->height * 4 * n_frames > LATTICE_ANIMATION_MAX_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
		                    "the animation has too many frames to show");
		return NULL;
	}
	if (!lattice_image_loader_set_size(loader, anim->width, anim->height, error))
		return NULL;
	for (i = 0; i < n_frames; i++)
	{
		guint delay = 0;
		GBytes *frame;

		if (cancellable_is_cancelled(cancellable, error))
			return NULL;
		frame = lattice_image_loader_next_frame(loader, &delay, error);
		if (frame == NULL)
			return NULL;
		g_ptr_array_add(anim->frames, frame);
		delay = MIN(delay, G_MAXUINT / 2);
		g_array_append_val(anim->delays, delay);
	}
	floor_delays(anim);
	return g_steal_pointer(&anim);
}
#endif

#ifdef LATTICE_HAVE_GLYCIN
/*
 * One decode through glycin (see lattice_media_decode_animation()).  On
 * failure *died says glycin's loader process went away under it, which
 * the caller retries; anything else is the image's fault.  @first_only
 * stops after a frame.
 */
static LatticeAnimation *
decode_glycin(
	GBytes        *data,
	guint          max_width,
	guint          max_height,
	gboolean       first_only,
	GCancellable  *cancellable,
	gboolean      *died,
	GError       **error
)
{
	g_autoptr(LatticeAnimation) anim = NULL;
	g_autoptr(GlyLoader) loader = NULL;
	g_autoptr(GlyImage) image = NULL;
	g_autoptr(GlyFrameRequest) request = NULL;
	gboolean still_first;
	guint src_w;
	guint src_h;
	guint dst_w;
	guint dst_h;
	gsize frame_bytes;

	/* the loader runs in glycin's sandbox; only 8-bit RGBA comes back */
	*died = FALSE;
	image = load_image(data, &loader, died, error);
	if (image == NULL)
		return NULL;

	/* the header's size, checked before any frame is decoded */
	src_w = gly_image_get_width(image);
	src_h = gly_image_get_height(image);
	if (src_w == 0 || src_h == 0 || src_w > LATTICE_MEDIA_MAX_DIMENSION || src_h > LATTICE_MEDIA_MAX_DIMENSION ||
	    (gint64)src_w * (gint64)src_h > LATTICE_MEDIA_MAX_DECODE_PIXELS)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE, "the image is too large to show");
		return NULL;
	}
	fit_size(src_w, src_h, CLAMP(max_width, 1, 4096), CLAMP(max_height, 1, 4096), &dst_w, &dst_h);
	frame_bytes = (gsize)dst_w * dst_h * 4;

	still_first = FALSE;
	anim = g_object_new(LATTICE_TYPE_ANIMATION, NULL);
	anim->width = dst_w;
	anim->height = dst_h;

	/* frames in order until glycin says there are no more (no looping) */
	request = gly_frame_request_new();
	gly_frame_request_set_scale(request, dst_w, dst_h);
	gly_frame_request_set_loop_animation(request, FALSE);
	for (;;)
	{
		g_autoptr(GlyFrame) frame = NULL;
		g_autoptr(GError) frame_error = NULL;
		GBytes *buf;
		gint64 delay_us;
		guint delay_ms;
		guint fw;
		guint fh;
		gsize stride;

		if (cancellable_is_cancelled(cancellable, error))
			return NULL;
		frame = gly_image_get_specific_frame(image, request, &frame_error);
		if (frame == NULL)
		{
			/*
			 * the end: NO_MORE_FRAMES after the last frame of an
			 * animation; a still image (its one frame had no delay)
			 * may refuse a second frame with any error
			 */
			if (anim->frames->len > 1 &&
			    g_error_matches(frame_error, GLY_LOADER_ERROR, GLY_LOADER_ERROR_NO_MORE_FRAMES))
				break;
			if (anim->frames->len == 1 && (still_first ||
			    g_error_matches(frame_error, GLY_LOADER_ERROR, GLY_LOADER_ERROR_NO_MORE_FRAMES)))
				break;
			*died = loader_died(frame_error);
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}

		/* the budget, before this frame is kept */
		if (anim->frames->len + 1 > LATTICE_ANIMATION_MAX_FRAMES ||
		    (gint64)frame_bytes * (anim->frames->len + 1) > LATTICE_ANIMATION_MAX_BYTES)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_TOO_LARGE,
			                    "the animation has too many frames to show");
			return NULL;
		}

		/* a frame must be what was asked for: 8-bit RGBA, within the header's size */
		fw = gly_frame_get_width(frame);
		fh = gly_frame_get_height(frame);
		stride = gly_frame_get_stride(frame);
		buf = gly_frame_get_buf_bytes(frame);
		if (gly_frame_get_memory_format(frame) != GLY_MEMORY_R8G8B8A8 || fw == 0 || fh == 0 ||
		    fw > src_w || fh > src_h || stride < (gsize)fw * 4 || buf == NULL ||
		    g_bytes_get_size(buf) < stride * (fh - 1) + (gsize)fw * 4)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}

		/* a loader that did scale: refit from what the first frame gave */
		if (anim->frames->len == 0 && (fw != src_w || fh != src_h))
		{
			fit_size(fw, fh, dst_w, dst_h, &anim->width, &anim->height);
			frame_bytes = (gsize)anim->width * anim->height * 4;
		}
		if (anim->width > fw || anim->height > fh)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image could not be read");
			return NULL;
		}
		g_ptr_array_add(anim->frames,
		                scale_frame(g_bytes_get_data(buf, NULL), stride, fw, fh, anim->width, anim->height));

		/*
		 * the delay: zero on the first frame may be a still image
		 * (decided by whether a second frame follows); in an
		 * animation it is raised to the floor, as is anything shorter
		 */
		delay_us = gly_frame_get_delay(frame);
		if (anim->frames->len == 1)
			still_first = delay_us <= 0;
		delay_ms = delay_us <= 0 ? 0 : (guint)MIN(delay_us / 1000, (gint64)(G_MAXUINT / 2));
		g_array_append_val(anim->delays, delay_ms);
		if (first_only)
			break;
	}

	floor_delays(anim);
	return g_steal_pointer(&anim);
}

/*
 * decode_glycin(), tried again when it was not the image's fault: glycin
 * reuses loader processes; one a hostile image killed fails the next
 * requests sent to it (while loading or between frames) although those
 * images are fine.  Such a failure is retried from the start on a fresh
 * loader, after a growing wait, at most LOADER_ATTEMPTS times; an image
 * glycin cannot read is not.
 */
static LatticeAnimation *
decode_glycin_retrying(
	GBytes        *data,
	guint          max_width,
	guint          max_height,
	gboolean       first_only,
	GCancellable  *cancellable,
	GError       **error
){
	guint attempt;

	for (attempt = 0;; attempt++)
	{
		g_autoptr(GError) local = NULL;
		LatticeAnimation *anim;
		gboolean died = FALSE;

		anim = decode_glycin(data, max_width, max_height, first_only, cancellable, &died, &local);
		if (anim != NULL)
			return anim;
		if (!died || attempt + 1 >= LOADER_ATTEMPTS)
		{
			g_propagate_error(error, g_steal_pointer(&local));
			return NULL;
		}
		/* a worker thread (or a blocking caller that asked for it) waits */
		g_usleep((gulong)LOADER_RETRY_US << attempt);
	}
}

/*
 * lattice_media_decode_still_glycin:
 *
 * The first frame of @data as tight RGBA rows (not premultiplied), scaled
 * to fit, the way up it is meant to be seen, through glycin's sandboxed
 * loaders and with all of decode_glycin()'s checks.  For the types
 * gdk-pixbuf is not asked about (HEIC).
 */
GBytes *
lattice_media_decode_still_glycin(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	guint   *width,
	guint   *height,
	GError **error
){
	g_autoptr(LatticeAnimation) anim = NULL;

	anim = decode_glycin_retrying(data, max_width, max_height, TRUE, NULL, error);
	if (anim == NULL)
		return NULL;
	*width = anim->width;
	*height = anim->height;
	return g_bytes_ref(g_ptr_array_index(anim->frames, 0));
}
#endif

/* lattice_media_decode_animation(), stopping between frames when cancelled */
static LatticeAnimation *
decode_animation_internal(
	GBytes        *data,
	guint          max_width,
	guint          max_height,
	GCancellable  *cancellable,
	GError       **error
){
	g_autofree gchar *mimetype = NULL;

	g_return_val_if_fail(data != NULL, NULL);
	if (g_bytes_get_size(data) == 0 || (gint64)g_bytes_get_size(data) > LATTICE_MEDIA_MAX_DECODE_BYTES)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the image is empty or too large");
		return NULL;
	}
	mimetype = lattice_media_sniff_mimetype(data, NULL);
	if (mimetype == NULL || (g_strcmp0(mimetype, "image/png") != 0 && g_strcmp0(mimetype, "image/jpeg") != 0 &&
	                         g_strcmp0(mimetype, "image/gif") != 0 && g_strcmp0(mimetype, "image/webp") != 0))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an image lattice draws");
		return NULL;
	}
#ifdef LATTICE_HAVE_GLYCIN
	return decode_glycin_retrying(data, max_width, max_height, FALSE, cancellable, error);
#elif defined(__ANDROID__)
	return decode_android(data, max_width, max_height, LATTICE_MEDIA_MAX_DECODE_PIXELS, FALSE, cancellable, error);
#else
#ifdef LATTICE_HAVE_IMAGEIO
	if (lattice_image_loader_available())
		return decode_imageio(data, max_width, max_height, cancellable, error);
#endif
	(void)max_width;
	(void)max_height;
	(void)cancellable;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
	                    "this build cannot decode animated images (built without glycin)");
	return NULL;
#endif
}

/**
 * lattice_media_decode_animation:
 * @data: an encoded image from a stranger (GIF, WebP, PNG/APNG, JPEG)
 * @max_width: the widest it is drawn, in pixels (1-4096)
 * @max_height: the tallest it is drawn, in pixels (1-4096)
 * @error: return location for a #GError
 *
 * Decodes every frame of an image for display, bounded before and while
 * it is decoded: at most %LATTICE_MEDIA_MAX_DECODE_BYTES of input, a
 * source of at most %LATTICE_MEDIA_MAX_DIMENSION per side and
 * %LATTICE_MEDIA_MAX_DECODE_PIXELS (checked from the header), each frame
 * scaled to fit @max_width x @max_height, and at most
 * %LATTICE_ANIMATION_MAX_FRAMES frames and %LATTICE_ANIMATION_MAX_BYTES
 * of decoded pixels (over either: %LATTICE_ERROR_TOO_LARGE, nothing
 * kept).  The type is sniffed from magic bytes; anything else is
 * %LATTICE_ERROR_INVALID, as is an image glycin cannot read.  A still
 * image gives one frame.  On Android an APNG does too.  Blocks: a frontend calls
 * lattice_media_decode_animation_async() instead.  Without glycin
 * (`GLYCIN=0`) it fails with %LATTICE_ERROR_NOT_SUPPORTED.
 *
 * Returns: (transfer full): the frames, or %NULL with @error set
 */
LatticeAnimation *
lattice_media_decode_animation(
	GBytes  *data,
	guint    max_width,
	guint    max_height,
	GError **error
){
	g_return_val_if_fail(data != NULL, NULL);
	return decode_animation_internal(data, max_width, max_height, NULL, error);
}

/* ── decoding off the main loop ─────────────────────────────────────── */

typedef struct
{
	GBytes *data;
	guint   max_width;
	guint   max_height;
} AnimationJob;

static void
animation_job_free(
	gpointer data
){
	AnimationJob *job = data;

	g_bytes_unref(job->data);
	g_free(job);
}

static void
animation_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	AnimationJob *job = data;
	GError *error = NULL;
	LatticeAnimation *anim;

	(void)source;
	if (g_task_return_error_if_cancelled(task))
		return;
	anim = decode_animation_internal(job->data, job->max_width, job->max_height, cancellable, &error);
	if (anim == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, anim, g_object_unref);
}

/**
 * lattice_media_decode_animation_async:
 * @data: an encoded image from a stranger (GIF, WebP, PNG/APNG, JPEG)
 * @max_width: the widest it is drawn, in pixels (1-4096)
 * @max_height: the tallest it is drawn, in pixels (1-4096)
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the frames
 * @user_data: data for @callback
 *
 * lattice_media_decode_animation() on a worker thread: decoding is CPU
 * work a frontend never does on its UI thread.  A cancelled request
 * finishes with %G_IO_ERROR_CANCELLED.
 */
void
lattice_media_decode_animation_async(
	GBytes              *data,
	guint                max_width,
	guint                max_height,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	AnimationJob *job;

	g_return_if_fail(data != NULL);
	task = g_task_new(NULL, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_media_decode_animation_async);
	g_task_set_return_on_cancel(task, TRUE);
	job = g_new0(AnimationJob, 1);
	job->data = g_bytes_ref(data);
	job->max_width = max_width;
	job->max_height = max_height;
	g_task_set_task_data(task, job, animation_job_free);
	g_task_run_in_thread(task, animation_thread);
}

/**
 * lattice_media_decode_animation_finish:
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full): the frames, or %NULL with @error set
 */
LatticeAnimation *
lattice_media_decode_animation_finish(
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── ui.gif_autoplay ─────────────────────────────────────────────────── */

/**
 * lattice_media_gif_autoplay_effective:
 * @config: (nullable): the configuration (%NULL: the defaults)
 * @desktop_animations: whether the desktop wants animations (GTK's
 *   `gtk-enable-animations`; %TRUE where there is no such setting)
 *
 * How the timeline plays animated images: `ui.gif_autoplay`, except that
 * with `ui.animations` off or @desktop_animations %FALSE nothing plays on
 * its own (`always` and `hover` become `click`; `never` stays).  The
 * image viewer always plays and does not ask.
 *
 * Returns: the mode to apply
 */
LatticeGifAutoplay
lattice_media_gif_autoplay_effective(
	LatticeConfig *config,
	gboolean       desktop_animations
){
	g_autofree gchar *value = NULL;
	LatticeGifAutoplay mode;
	gboolean animations;

	/* the configured mode (the schema's default without a config) */
	mode = LATTICE_GIF_AUTOPLAY_ALWAYS;
	animations = TRUE;
	if (config != NULL)
	{
		value = lattice_config_get_string(config, "ui.gif_autoplay");
		animations = lattice_config_get_boolean(config, "ui.animations");
		if (g_strcmp0(value, "hover") == 0)
			mode = LATTICE_GIF_AUTOPLAY_HOVER;
		else if (g_strcmp0(value, "click") == 0)
			mode = LATTICE_GIF_AUTOPLAY_CLICK;
		else if (g_strcmp0(value, "never") == 0)
			mode = LATTICE_GIF_AUTOPLAY_NEVER;
	}

	/* motion turned off anywhere: nothing starts by itself */
	if ((!animations || !desktop_animations) &&
	    (mode == LATTICE_GIF_AUTOPLAY_ALWAYS || mode == LATTICE_GIF_AUTOPLAY_HOVER))
		mode = LATTICE_GIF_AUTOPLAY_CLICK;
	return mode;
}
