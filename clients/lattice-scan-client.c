/* lattice-scan-client.c - reading a QR code with the camera, shared by the windowed frontends
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   autovideosrc ! videoconvert ! videoscale
 *     ! video/x-raw,format=GRAY8,width=640,height=480
 *     [! zbar binary=true]  ! appsink
 *
 * The appsink's frames are the preview and, without the zbar element, are
 * decoded by liblattice (lattice_qr_decode_gray(), a few times a second).
 * When gst-plugins-bad's `zbar` element is installed with its `binary`
 * property, its "barcode" element messages are used instead; their `type`
 * and `symbol-bytes` fields go through lattice_qr_payload_from_scanner()
 * (unit-tested in tests/test-qr.c).
 *
 * A frame of the code carries the one-time secret: the frontend drops a
 * preview as soon as the next one is there, and the pipeline is torn down
 * with the first code.  GStreamer's own buffers are not under lattice's
 * control and are not wiped.
 *
 * Nothing waits on the main loop: GStreamer starts, the camera opens and
 * closes on one thread, in order; a picture is decoded on a worker, one at a
 * time.  Whoever closes the scanner hears nothing after, whatever is still
 * on its way.
 */

#include "lattice-scan-client.h"

#ifdef LATTICE_HAVE_GST

#include <string.h>

#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>

/* How often frames are pulled, and decoded without the zbar element. */
#define SCAN_POLL_MS   (66)
#define SCAN_DECODE_US (250 * 1000)

struct _LatticeScanner
{
	LatticeScanFrame  frame;
	LatticeScanDone   done;
	gpointer          user_data;
	guint             ref;          /* the frontend's, and one for each worker that answers; main thread only */
	gboolean          ended;        /* a code, or no camera: said once */
	gboolean          closed;       /* nobody is told anything any more */
	GCancellable     *cancel;       /* closed while the camera is still being opened */
	GstElement       *pipeline;     /* NULL until it is open */
	GstElement       *sink;
	guint             poll_id;
	guint             bus_id;
	guint             end_id;
	gboolean          zbar_element;
	gboolean          decoding;     /* a worker has a picture: one at a time */
	gint64            last_decode;
	GBytes           *payload;
	const gchar      *why;
};

/* ── the camera, on a thread of its own ───────────────────────────────── */

/* What one job of the camera's thread is: one to open, or one to close. */
typedef struct
{
	GTask      *open;     /* its task data is an Opening */
	GstElement *close;
} CameraJob;

typedef struct
{
	gchar       *source;
	GstElement  *pipeline;
	GstElement  *sink;
	gboolean     zbar_element;
	const gchar *why;       /* it did not open */
} Opening;

static void
opening_free(
	gpointer data
){
	Opening *o = data;

	g_clear_object(&o->sink);
	g_clear_object(&o->pipeline);
	g_free(o->source);
	g_free(o);
}

/* gst-plugins-bad's zbar element, if it can run in binary mode. */
static gboolean
zbar_element_usable(void)
{
	g_autoptr(GstElement) probe = gst_element_factory_make("zbar", NULL);

	if (probe == NULL)
		return FALSE;
	gst_object_ref_sink(probe);
	return g_object_class_find_property(G_OBJECT_GET_CLASS(probe), "binary") != NULL;
}

/* Builds and starts the pipeline; o->why says why it did not. */
static void
open_camera(
	Opening      *o,
	GCancellable *cancel
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *description = NULL;

	/* the first one of a profile scans every plugin: seconds */
	if (!gst_init_check(NULL, NULL, &error))
	{
		o->why = "The camera is not available (GStreamer could not start).";
		return;
	}
	o->zbar_element = o->source == NULL && zbar_element_usable();
	description = g_strdup_printf("%s ! videoconvert ! videoscale ! video/x-raw,format=GRAY8,width=640,height=480 ! %s"
	                              "appsink name=sink max-buffers=1 drop=true sync=false emit-signals=false",
	                              o->source != NULL ? o->source : "autovideosrc",
	                              o->zbar_element ? "zbar binary=true message=true cache=true ! " : "");
	o->pipeline = gst_parse_launch(description, &error);
	if (o->pipeline != NULL)
		gst_object_ref_sink(o->pipeline);
	/* a missing element gives a pipeline without it, and an error */
	if (o->pipeline == NULL || error != NULL)
		o->why = "The camera pipeline could not be built (is gst-plugins-base installed?).";
	else if ((o->sink = gst_bin_get_by_name(GST_BIN(o->pipeline), "sink")) == NULL)
		o->why = "The camera pipeline has no sink.";
	/* closed before it was open: the camera is not even tried */
	else if (!g_cancellable_is_cancelled(cancel) &&
	         gst_element_set_state(o->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
		o->why = "No camera could be opened. Scan from an image file instead.";
	if (o->pipeline != NULL && (o->why != NULL || g_cancellable_is_cancelled(cancel)))
	{
		(void)gst_element_set_state(o->pipeline, GST_STATE_NULL);
		g_clear_object(&o->sink);
		g_clear_object(&o->pipeline);
	}
}

static void
camera_job(
	gpointer data,
	gpointer user_data
){
	CameraJob *job = data;

	(void)user_data;
	if (job->open != NULL)
	{
		open_camera(g_task_get_task_data(job->open), g_task_get_cancellable(job->open));
		g_task_return_boolean(job->open, TRUE);
		g_object_unref(job->open);
	}
	if (job->close != NULL)
	{
		(void)gst_element_set_state(job->close, GST_STATE_NULL);
		gst_object_unref(job->close);
	}
	g_free(job);
}

/* One thread for it all, in the order asked for: a camera that is opened
 * again waits until it was closed. */
static void
camera_push(
	GTask      *open,
	GstElement *close
){
	static GThreadPool *pool;
	CameraJob *job = g_new0(CameraJob, 1);

	if (g_once_init_enter_pointer(&pool))
		g_once_init_leave_pointer(&pool, g_thread_pool_new(camera_job, NULL, 1, FALSE, NULL));
	job->open = open;
	job->close = close;
	(void)g_thread_pool_push(pool, job, NULL);
}

/* ── the main loop's side ─────────────────────────────────────────────── */

static LatticeScanner *
scanner_ref(
	LatticeScanner *self
){
	self->ref++;
	return self;
}

static void
scanner_unref(
	LatticeScanner *self
){
	if (--self->ref > 0)
		return;
	g_clear_object(&self->cancel);
	g_clear_pointer(&self->payload, g_bytes_unref);
	g_free(self);
}

/* Stops the camera; safe to call twice. */
static void
stop(
	LatticeScanner *self
){
	g_cancellable_cancel(self->cancel);
	g_clear_handle_id(&self->poll_id, g_source_remove);
	g_clear_handle_id(&self->bus_id, g_source_remove);
	g_clear_object(&self->sink);
	if (self->pipeline != NULL)
		camera_push(NULL, g_steal_pointer(&self->pipeline));
}

void
lattice_scanner_free(
	LatticeScanner *self
){
	if (self == NULL)
		return;
	self->closed = TRUE;
	stop(self);
	g_clear_handle_id(&self->end_id, g_source_remove);
	scanner_unref(self);
}

static gboolean
on_end(
	gpointer user_data
){
	LatticeScanner *self = scanner_ref(user_data);

	self->end_id = 0;
	stop(self);
	/* the frontend may free it from here */
	self->done(self->payload, self->why, self->user_data);
	g_clear_pointer(&self->payload, g_bytes_unref);
	scanner_unref(self);
	return G_SOURCE_REMOVE;
}

/* The answer comes from the main loop, never from what found it. */
static void
end(
	LatticeScanner *self,
	GBytes         *payload,
	const gchar    *why
){
	if (self->ended)
		return;
	self->ended = TRUE;
	self->payload = payload != NULL ? g_bytes_ref(payload) : NULL;
	self->why = why;
	self->end_id = g_idle_add(on_end, self);
}

/* zbar element messages and pipeline errors. */
static gboolean
on_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    user_data
){
	LatticeScanner *self = user_data;

	(void)bus;
	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT)
	{
		const GstStructure *s = gst_message_get_structure(message);

		if (s != NULL && gst_structure_has_name(s, "barcode"))
		{
			const GValue *value = gst_structure_get_value(s, "symbol-bytes");
			GBytes *bytes = (value != NULL && G_VALUE_HOLDS(value, G_TYPE_BYTES)) ? g_value_get_boxed(value) : NULL;
			g_autoptr(GBytes) payload = lattice_qr_payload_from_scanner(gst_structure_get_string(s, "type"), bytes, NULL);

			if (payload != NULL)
				end(self, payload, NULL);
		}
	}
	else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
	{
		g_autoptr(GError) error = NULL;

		gst_message_parse_error(message, &error, NULL);
		g_message("camera: %s", error != NULL ? error->message : "unknown error");
		end(self, NULL, "No camera could be opened. Scan from an image file instead.");
	}
	return G_SOURCE_CONTINUE;
}

/* A picture of the code is as secret as the code. */
typedef struct
{
	guint8 *data;
	gsize   size;
} Gray;

static void
gray_free(
	gpointer data
){
	Gray *gray = data;

	memset(gray->data, 0, gray->size);
	/* the wipe is not for the compiler to leave out */
	__asm__ __volatile__("" : : "r"(gray->data) : "memory");
	g_free(gray->data);
	g_free(gray);
}

typedef struct
{
	GBytes *gray;
	guint   width;
	guint   height;
	guint   stride;
} Picture;

static void
picture_free(
	gpointer data
){
	g_bytes_unref(((Picture *)data)->gray);
	g_free(data);
}

static void
decode_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	Picture *p = data;

	(void)source;
	(void)cancellable;
	g_task_return_pointer(task, lattice_qr_decode_gray(g_bytes_get_data(p->gray, NULL), g_bytes_get_size(p->gray), p->width, p->height,
	                                                   p->stride, NULL), (GDestroyNotify)g_bytes_unref);
}

static void
on_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeScanner *self = user_data;
	g_autoptr(GBytes) payload = g_task_propagate_pointer(G_TASK(result), NULL);

	(void)source;
	self->decoding = FALSE;
	if (payload != NULL && !self->closed)
		end(self, payload, NULL);
	scanner_unref(self);
}

/* The newest frame: preview it and, without the zbar element, have it decoded. */
static gboolean
on_poll(
	gpointer user_data
){
	LatticeScanner *self = user_data;
	g_autoptr(GstSample) sample = NULL;
	g_autoptr(GBytes) copy = NULL;
	GstVideoInfo info;
	GstVideoFrame frame;
	GstBuffer *buffer;
	GstCaps *caps;
	guint width;
	guint height;
	gsize stride;
	gint64 now;

	if (self->ended)
		return G_SOURCE_CONTINUE;
	/* never waits: the one there is, or none */
	sample = gst_app_sink_try_pull_sample(GST_APP_SINK(self->sink), 0);
	if (sample == NULL)
		return G_SOURCE_CONTINUE;
	caps = gst_sample_get_caps(sample);
	buffer = gst_sample_get_buffer(sample);
	if (caps == NULL || buffer == NULL || !gst_video_info_from_caps(&info, caps) ||
	    GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_GRAY8 || !gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ))
		return G_SOURCE_CONTINUE;
	width = (guint)GST_VIDEO_INFO_WIDTH(&info);
	height = (guint)GST_VIDEO_INFO_HEIGHT(&info);
	stride = (gsize)GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
	{
		Gray *gray = g_new(Gray, 1);

		gray->size = stride * (gsize)height;
		gray->data = g_memdup2(GST_VIDEO_FRAME_PLANE_DATA(&frame, 0), gray->size);
		copy = g_bytes_new_with_free_func(gray->data, gray->size, gray_free, gray);
	}
	gst_video_frame_unmap(&frame);
	now = g_get_monotonic_time();
	if (!self->zbar_element && !self->decoding && now - self->last_decode >= SCAN_DECODE_US)
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_decoded, scanner_ref(self));
		Picture *p = g_new0(Picture, 1);

		self->last_decode = now;
		self->decoding = TRUE;
		p->gray = g_bytes_ref(copy);
		p->width = width;
		p->height = height;
		p->stride = (guint)stride;
		g_task_set_task_data(task, p, picture_free);
		g_task_run_in_thread(task, decode_thread);
	}
	self->frame(copy, width, height, (guint)stride, self->user_data);
	return G_SOURCE_CONTINUE;
}

/* The camera is open, or is not; or nobody waits for it any more. */
static void
on_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeScanner *self = user_data;
	Opening *o = g_task_get_task_data(G_TASK(result));

	(void)source;
	self->pipeline = g_steal_pointer(&o->pipeline);
	self->sink = g_steal_pointer(&o->sink);
	self->zbar_element = o->zbar_element;
	if (self->closed)
		stop(self);
	else if (o->why != NULL)
		end(self, NULL, o->why);
	else
	{
		g_autoptr(GstBus) bus = gst_element_get_bus(self->pipeline);

		self->bus_id = gst_bus_add_watch(bus, on_bus, self);
		self->poll_id = g_timeout_add(SCAN_POLL_MS, on_poll, self);
	}
	scanner_unref(self);
}

LatticeScanner *
lattice_scanner_new(
	const gchar      *source,
	LatticeScanFrame  frame,
	LatticeScanDone   done,
	gpointer          user_data
){
	LatticeScanner *self = g_new0(LatticeScanner, 1);
	Opening *o = g_new0(Opening, 1);
	GTask *task;

	self->ref = 1;
	self->frame = frame;
	self->done = done;
	self->user_data = user_data;
	self->cancel = g_cancellable_new();
	o->source = g_strdup(source);
	task = g_task_new(NULL, self->cancel, on_opened, scanner_ref(self));
	g_task_set_check_cancellable(task, FALSE);
	g_task_set_task_data(task, o, opening_free);
	camera_push(task, NULL);
	return self;
}

#endif /* LATTICE_HAVE_GST */
