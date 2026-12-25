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
	GstElement       *pipeline;
	GstElement       *sink;
	guint             poll_id;
	guint             bus_id;
	guint             end_id;
	gboolean          zbar_element;
	gint64            last_decode;
	GBytes           *payload;
	const gchar      *why;
};

/* Stops the camera; safe to call twice. */
static void
stop(
	LatticeScanner *self
){
	g_clear_handle_id(&self->poll_id, g_source_remove);
	g_clear_handle_id(&self->bus_id, g_source_remove);
	if (self->pipeline != NULL)
		gst_element_set_state(self->pipeline, GST_STATE_NULL);
	g_clear_object(&self->sink);
	g_clear_object(&self->pipeline);
}

void
lattice_scanner_free(
	LatticeScanner *self
){
	if (self == NULL)
		return;
	stop(self);
	g_clear_handle_id(&self->end_id, g_source_remove);
	g_clear_pointer(&self->payload, g_bytes_unref);
	g_free(self);
}

static gboolean
on_end(
	gpointer user_data
){
	LatticeScanner *self = user_data;
	g_autoptr(GBytes) payload = g_steal_pointer(&self->payload);

	self->end_id = 0;
	stop(self);
	/* the frontend may free it from here */
	self->done(payload, self->why, self->user_data);
	return G_SOURCE_REMOVE;
}

/* The answer comes from the main loop, never from what found it. */
static void
end(
	LatticeScanner *self,
	GBytes         *payload,
	const gchar    *why
){
	if (self->end_id != 0)
		return;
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

/* The newest frame: preview it and, without the zbar element, decode it. */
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

	if (self->end_id != 0)
		return G_SOURCE_CONTINUE;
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
	if (!self->zbar_element && now - self->last_decode >= SCAN_DECODE_US)
	{
		g_autoptr(GBytes) payload = NULL;

		self->last_decode = now;
		payload = lattice_qr_decode_gray(g_bytes_get_data(copy, NULL), g_bytes_get_size(copy), width, height, (guint)stride, NULL);
		if (payload != NULL)
			end(self, payload, NULL);
	}
	self->frame(copy, width, height, (guint)stride, self->user_data);
	return G_SOURCE_CONTINUE;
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

/* Builds and starts the pipeline.  Returns: why it did not, or NULL */
static const gchar *
start(
	LatticeScanner *self,
	const gchar    *source
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *description = NULL;
	g_autoptr(GstBus) bus = NULL;

	if (!gst_init_check(NULL, NULL, &error))
		return "The camera is not available (GStreamer could not start).";
	self->zbar_element = source == NULL && zbar_element_usable();
	description = g_strdup_printf("%s ! videoconvert ! videoscale ! video/x-raw,format=GRAY8,width=640,height=480 ! %s"
	                              "appsink name=sink max-buffers=1 drop=true sync=false emit-signals=false",
	                              source != NULL ? source : "autovideosrc",
	                              self->zbar_element ? "zbar binary=true message=true cache=true ! " : "");
	self->pipeline = gst_parse_launch(description, &error);
	if (self->pipeline != NULL)
		gst_object_ref_sink(self->pipeline);
	/* a missing element gives a pipeline without it, and an error */
	if (self->pipeline == NULL || error != NULL)
		return "The camera pipeline could not be built (is gst-plugins-base installed?).";
	self->sink = gst_bin_get_by_name(GST_BIN(self->pipeline), "sink");
	if (self->sink == NULL)
		return "The camera pipeline has no sink.";
	bus = gst_element_get_bus(self->pipeline);
	self->bus_id = gst_bus_add_watch(bus, on_bus, self);
	if (gst_element_set_state(self->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
		return "No camera could be opened. Scan from an image file instead.";
	self->poll_id = g_timeout_add(SCAN_POLL_MS, on_poll, self);
	return NULL;
}

LatticeScanner *
lattice_scanner_new(
	const gchar      *source,
	LatticeScanFrame  frame,
	LatticeScanDone   done,
	gpointer          user_data
){
	LatticeScanner *self = g_new0(LatticeScanner, 1);
	const gchar *why;

	self->frame = frame;
	self->done = done;
	self->user_data = user_data;
	why = start(self, source);
	if (why != NULL)
		end(self, NULL, why);
	return self;
}

#endif /* LATTICE_HAVE_GST */
