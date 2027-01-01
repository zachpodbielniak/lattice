/* lattice-screen-android.c - the pictures of an Android phone's screen
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Android draws the shared screen into the buffers of an AImageReader, as
 * often as something on it changes, and not at all while it is still.  The
 * frontend asks the user and starts it (lattice_screen_cast_set_phone());
 * here is where the pictures go, and "latticescreensrc", a live source that
 * takes them from there for the call:
 *
 *   - at most SCREEN_FPS a second, always the newest one, so that the last
 *     change is never the one left out;
 *   - the last one again each second while the screen is still, for whoever
 *     joins late;
 *   - in the size a call sends at most: Android scales, not the processor.
 *
 * A phone that is turned or unfolded gets a new reader in the new shape.
 */

#include "call/lattice-call-private.h"
#include "call/lattice-screen-private.h"

#if defined(LATTICE_HAVE_CALLS) && defined(__ANDROID__)

#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>

#include <media/NdkImageReader.h>
#include <string.h>

#include <matrix-glib-rtc.h>

#define SCREEN_FPS     (15)
/* one is read, one is drawn, one waits */
#define SCREEN_IMAGES  (3)
#define STILL_AGAIN_US (G_USEC_PER_SEC)

/* A reader lives as long as somebody reads it. */
typedef struct
{
	AImageReader  *reader;
	ANativeWindow *window;   /* the reader's own */
} Place;

/* The one screen of the phone. */
static struct
{
	GMutex  lock;
	GCond   cond;
	Place  *place;     /* the newest */
	Place  *before;    /* until the capture has left it; main thread only */
	guint   changes;   /* counts the pictures, and the places */
} feed;

static void
place_clear(
	gpointer data
){
	Place *place = data;

	g_clear_pointer(&place->reader, AImageReader_delete);
}

static void
place_unref(
	Place *place
){
	g_atomic_rc_box_release_full(place, place_clear);
}

/* A picture is there: on the reader's own thread. */
static void
on_picture(
	void         *context,
	AImageReader *reader
){
	(void)context;
	(void)reader;
	g_mutex_lock(&feed.lock);
	feed.changes++;
	g_cond_broadcast(&feed.cond);
	g_mutex_unlock(&feed.lock);
}

static void
set_place(
	Place *place
){
	Place *old;

	g_mutex_lock(&feed.lock);
	old = feed.place;
	feed.place = place;
	feed.changes++;
	g_cond_broadcast(&feed.cond);
	g_mutex_unlock(&feed.lock);
	g_clear_pointer(&feed.before, place_unref);
	feed.before = old;
}

gpointer
lattice_screen_feed_open_internal(
	gint    *width,
	gint    *height,
	GError **error
){
	AImageReader_ImageListener listener = { 0 };
	Place *place = g_atomic_rc_box_new0(Place);
	gdouble scale = MIN(1.0, MIN((gdouble)MATRIX_RTC_SCREEN_SHARE_MAX_WIDTH / *width,
	                             (gdouble)MATRIX_RTC_SCREEN_SHARE_MAX_HEIGHT / *height));

	/* even: the encoder halves the colours */
	*width = MAX(2, (gint)(*width * scale) & ~1);
	*height = MAX(2, (gint)(*height * scale) & ~1);
	listener.onImageAvailable = on_picture;
	if (AImageReader_new(*width, *height, AIMAGE_FORMAT_RGBA_8888, SCREEN_IMAGES, &place->reader) != AMEDIA_OK ||
	    AImageReader_setImageListener(place->reader, &listener) != AMEDIA_OK ||
	    AImageReader_getWindow(place->reader, &place->window) != AMEDIA_OK)
	{
		place_unref(place);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_FAILED, "no buffers for the screen");
		return NULL;
	}
	set_place(place);
	return place->window;
}

void
lattice_screen_feed_forget_internal(void)
{
	g_clear_pointer(&feed.before, place_unref);
}

void
lattice_screen_feed_close_internal(void)
{
	set_place(NULL);
	lattice_screen_feed_forget_internal();
}

/* ── the source ──────────────────────────────────────────────────────── */

#define LATTICE_TYPE_SCREEN_SRC (lattice_screen_src_get_type())
G_DECLARE_FINAL_TYPE(LatticeScreenSrc, lattice_screen_src, LATTICE, SCREEN_SRC, GstPushSrc)

struct _LatticeScreenSrc
{
	GstPushSrc parent_instance;

	gboolean   flushing;   /* under feed.lock */
	guint      seen;       /* of feed.changes */
	gint64     next;       /* no picture before this time */
	GstBuffer *last;
	gint       last_w;
	gint       last_h;
	gint       width;      /* the caps' */
	gint       height;
};

G_DEFINE_FINAL_TYPE(LatticeScreenSrc, lattice_screen_src, GST_TYPE_PUSH_SRC)

static GstStaticPadTemplate screen_template =
	GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS, GST_STATIC_CAPS(GST_VIDEO_CAPS_MAKE("RGBA")));

/* The newest picture of @place, or NULL when there is no new one. */
static GstBuffer *
take_picture(
	Place *place,
	gint  *width,
	gint  *height
){
	AImage *image = NULL;
	GstBuffer *buffer = NULL;
	GstMapInfo map;
	guint8 *data = NULL;
	int length = 0;
	gint32 w = 0;
	gint32 h = 0;
	gint32 stride = 0;
	gint y;

	if (AImageReader_acquireLatestImage(place->reader, &image) != AMEDIA_OK || image == NULL)
		return NULL;
	if (AImage_getWidth(image, &w) == AMEDIA_OK && AImage_getHeight(image, &h) == AMEDIA_OK &&
	    AImage_getPlaneData(image, 0, &data, &length) == AMEDIA_OK &&
	    AImage_getPlaneRowStride(image, 0, &stride) == AMEDIA_OK && data != NULL && w > 0 && h > 0 &&
	    stride >= w * 4 && (gint64)stride * (h - 1) + (gint64)w * 4 <= (gint64)length)
	{
		buffer = gst_buffer_new_allocate(NULL, (gsize)w * 4 * h, NULL);
		if (gst_buffer_map(buffer, &map, GST_MAP_WRITE))
		{
			for (y = 0; y < h; y++)
				memcpy(map.data + (gsize)y * w * 4, data + (gsize)y * stride, (gsize)w * 4);
			gst_buffer_unmap(buffer, &map);
			*width = w;
			*height = h;
		}
		else
			gst_clear_buffer(&buffer);
	}
	AImage_delete(image);
	return buffer;
}

static GstFlowReturn
lattice_screen_src_create(
	GstPushSrc  *src,
	GstBuffer  **out
){
	LatticeScreenSrc *self = LATTICE_SCREEN_SRC(src);
	gint64 again = g_get_monotonic_time() + STILL_AGAIN_US;

	for (;;)
	{
		GstBuffer *buffer = NULL;
		Place *place;
		gint64 now;

		g_mutex_lock(&feed.lock);
		for (;;)
		{
			gboolean changed = self->seen != feed.changes;

			now = g_get_monotonic_time();
			if (self->flushing || (changed && now >= self->next) || (self->last != NULL && now >= again))
				break;
			if (!changed && self->last == NULL)
				g_cond_wait(&feed.cond, &feed.lock);
			else
				(void)g_cond_wait_until(&feed.cond, &feed.lock, changed ? self->next : again);
		}
		if (self->flushing)
		{
			g_mutex_unlock(&feed.lock);
			return GST_FLOW_FLUSHING;
		}
		self->seen = feed.changes;
		place = feed.place != NULL ? g_atomic_rc_box_acquire(feed.place) : NULL;
		g_mutex_unlock(&feed.lock);
		if (place != NULL)
		{
			buffer = take_picture(place, &self->last_w, &self->last_h);
			place_unref(place);
		}
		if (buffer != NULL)
		{
			/* takes over the reference */
			gst_clear_buffer(&self->last);
			self->last = buffer;
		}
		/* nothing drawn yet, or only a new place: wait for its picture */
		if (self->last == NULL || (buffer == NULL && now < again))
			continue;
		self->next = now + G_USEC_PER_SEC / SCREEN_FPS;
		break;
	}
	if (self->last_w != self->width || self->last_h != self->height)
	{
		g_autoptr(GstCaps) caps = NULL;

		caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "RGBA", "width", G_TYPE_INT, self->last_w,
		                           "height", G_TYPE_INT, self->last_h, "framerate", GST_TYPE_FRACTION, SCREEN_FPS, 1,
		                           "pixel-aspect-ratio", GST_TYPE_FRACTION, 1, 1, NULL);
		if (!gst_base_src_set_caps(GST_BASE_SRC(src), caps))
			return GST_FLOW_NOT_NEGOTIATED;
		self->width = self->last_w;
		self->height = self->last_h;
	}
	/* the same pixels, with a time of its own */
	*out = gst_buffer_copy(self->last);
	return GST_FLOW_OK;
}

static gboolean
set_flushing(
	GstBaseSrc *src,
	gboolean    flushing
){
	g_mutex_lock(&feed.lock);
	LATTICE_SCREEN_SRC(src)->flushing = flushing;
	g_cond_broadcast(&feed.cond);
	g_mutex_unlock(&feed.lock);
	return TRUE;
}

static gboolean
lattice_screen_src_unlock(
	GstBaseSrc *src
){
	return set_flushing(src, TRUE);
}

static gboolean
lattice_screen_src_unlock_stop(
	GstBaseSrc *src
){
	return set_flushing(src, FALSE);
}

/* The caps come with the first picture (create()). */
static gboolean
lattice_screen_src_negotiate(
	GstBaseSrc *src
){
	(void)src;
	return TRUE;
}

static gboolean
lattice_screen_src_stop(
	GstBaseSrc *src
){
	LatticeScreenSrc *self = LATTICE_SCREEN_SRC(src);

	gst_clear_buffer(&self->last);
	self->width = 0;
	self->height = 0;
	return TRUE;
}

static void
lattice_screen_src_class_init(
	LatticeScreenSrcClass *klass
){
	GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
	GstBaseSrcClass *base_class = GST_BASE_SRC_CLASS(klass);

	gst_element_class_add_static_pad_template(element_class, &screen_template);
	gst_element_class_set_static_metadata(element_class, "Android screen", "Source/Video",
	                                      "The shared screen of a phone", "Zach Podbielniak");
	base_class->stop = lattice_screen_src_stop;
	base_class->unlock = lattice_screen_src_unlock;
	base_class->unlock_stop = lattice_screen_src_unlock_stop;
	base_class->negotiate = lattice_screen_src_negotiate;
	GST_PUSH_SRC_CLASS(klass)->create = lattice_screen_src_create;
}

static void
lattice_screen_src_init(
	LatticeScreenSrc *self
){
	gst_base_src_set_live(GST_BASE_SRC(self), TRUE);
	gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
	gst_base_src_set_do_timestamp(GST_BASE_SRC(self), TRUE);
}

GstElement *
lattice_screen_feed_source_new_internal(void)
{
	return g_object_new(LATTICE_TYPE_SCREEN_SRC, NULL);
}

#else

gpointer
lattice_screen_feed_open_internal(
	gint    *width,
	gint    *height,
	GError **error
){
	(void)width;
	(void)height;
	(void)error;
	/* the tests' phone looks at no picture */
	return GINT_TO_POINTER(1);
}

void
lattice_screen_feed_forget_internal(void)
{
}

void
lattice_screen_feed_close_internal(void)
{
}

#ifdef LATTICE_HAVE_CALLS
GstElement *
lattice_screen_feed_source_new_internal(void)
{
	return NULL;
}
#endif

#endif
