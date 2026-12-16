/* lattice-gtk-scan.c - scanning the other side's QR code: an image file, or the camera
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two ways to read a QR code; both end in
 * lattice_verification_session_scan_qr() (verification: matrix-glib
 * checks every key in the code) or lattice_gtk_qr_login_scanned() (sign
 * in with QR: liblattice parses the code strictly):
 *
 *   image file   GtkFileDialog, the size checked before the file is read,
 *                decoded by liblattice (lattice_qr_decode_image(): zbar in
 *                binary mode, gdk-pixbuf or PGM)
 *   camera       (GST=1) a GStreamer pipeline
 *                  autovideosrc ! videoconvert ! videoscale
 *                    ! video/x-raw,format=GRAY8,width=640,height=480
 *                    [! zbar binary=true]  ! appsink
 *                The appsink's frames are the preview (a G8 GdkMemoryTexture)
 *                and, without the zbar element, are decoded by liblattice
 *                (lattice_qr_decode_gray(), a few times a second).  When
 *                gst-plugins-bad's `zbar` element is installed with its
 *                `binary` property, its "barcode" element messages are used
 *                instead; their `type` and `symbol-bytes` fields go through
 *                lattice_qr_payload_from_scanner() (unit-tested in
 *                tests/test-qr.c).  The camera path itself needs hardware
 *                and is not unit-tested.
 *
 * A frame of the code carries the one-time secret: preview textures are
 * dropped as soon as they are replaced and the pipeline is torn down when
 * the dialog closes.  GStreamer's own buffers are not under lattice's
 * control and are not wiped.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_HAVE_GST
#include <gst/gst.h>
#include <gst/app/gstappsink.h>
#include <gst/video/video.h>
#endif

/* ── shared: hand a payload to the session ───────────────────────────── */

static void
deliver(
	LatticeGtkBackend *self,
	GObject           *target,
	GBytes            *payload,
	GError            *decode_error
){
	g_autoptr(GError) error = NULL;

	if (payload == NULL)
	{
		lattice_gtk_toast(self, decode_error != NULL ? decode_error->message : "No QR code was found");
		return;
	}
	if (LATTICE_IS_QR_LOGIN(target))
		lattice_gtk_qr_login_scanned(self, LATTICE_QR_LOGIN(target), payload);
	else if (!lattice_verification_session_scan_qr(LATTICE_VERIFICATION_SESSION(target), payload, &error))
		lattice_gtk_toast(self, error->message);
}

/* ── from an image file ──────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	GObject           *target;   /* LatticeVerificationSession or LatticeQrLogin */
} ScanFile;

static void
scan_file_free(
	ScanFile *s
){
	g_clear_object(&s->target);
	g_free(s);
}

static void
on_file_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanFile *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) payload = NULL;

	(void)source;
	payload = lattice_qr_decode_finish(result, &error);
	deliver(s->backend, s->target, payload, error);
	scan_file_free(s);
}

static void
on_file_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanFile *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *data = NULL;
	gsize len = 0;

	if (!g_file_load_contents_finish(G_FILE(source), result, &data, &len, NULL, &error))
	{
		lattice_gtk_toast(s->backend, error->message);
		scan_file_free(s);
		return;
	}
	/* the code is read on a worker thread */
	bytes = g_bytes_new_take(g_steal_pointer(&data), len);
	lattice_qr_decode_image_async(bytes, NULL, on_file_decoded, s);
}

static void
on_file_info(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanFile *s = user_data;
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GError) error = NULL;
	goffset size;

	info = g_file_query_info_finish(G_FILE(source), result, &error);
	if (info == NULL)
	{
		lattice_gtk_toast(s->backend, error->message);
		scan_file_free(s);
		return;
	}
	/* bounded before a byte is read */
	size = g_file_info_get_size(info);
	if (g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR || size <= 0 ||
	    size > LATTICE_QR_DECODE_MAX_BYTES)
	{
		lattice_gtk_toast(s->backend, "That file is not an image of a usable size");
		scan_file_free(s);
		return;
	}
	g_file_load_contents_async(G_FILE(source), NULL, on_file_loaded, s);
}

static void
on_file_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanFile *s = user_data;
	g_autoptr(GFile) file = NULL;

	file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
	if (file == NULL)
	{
		scan_file_free(s);
		return;
	}
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                        G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL, on_file_info, s);
}

/**
 * lattice_gtk_scan_file:
 * @self: the backend
 * @target: a #LatticeVerificationSession whose other side shows a QR
 *   code, or a #LatticeQrLogin to scan the other device's code for
 *
 * "Scan from image file…": a photo or screenshot of the other side's code.
 */
void
lattice_gtk_scan_file(
	LatticeGtkBackend *self,
	GObject           *target
){
	g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
	g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
	ScanFile *s;

	gtk_file_filter_set_name(filter, "Images");
	gtk_file_filter_add_mime_type(filter, "image/png");
	gtk_file_filter_add_mime_type(filter, "image/jpeg");
	gtk_file_filter_add_mime_type(filter, "image/gif");
	gtk_file_filter_add_mime_type(filter, "image/webp");
	gtk_file_filter_add_suffix(filter, "pgm");
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_filters(chooser, G_LIST_MODEL(filters));
	gtk_file_dialog_set_title(chooser, "Scan a QR code from an image");
	s = g_new0(ScanFile, 1);
	s->backend = self;
	s->target = g_object_ref(target);
	gtk_file_dialog_open(chooser, GTK_WINDOW(self->window), NULL, on_file_chosen, s);
}

/* ── from the camera ─────────────────────────────────────────────────── */

/**
 * lattice_gtk_scan_camera_available:
 *
 * Returns: whether this build can scan with a camera (GStreamer and the
 *   library's decoder); whether a camera exists is only known on trying
 */
gboolean
lattice_gtk_scan_camera_available(void)
{
#ifdef LATTICE_HAVE_GST
	return lattice_qr_can_decode();
#else
	return FALSE;
#endif
}

#ifdef LATTICE_HAVE_GST

/* How often frames are pulled, and decoded without the zbar element. */
#define SCAN_POLL_MS      (66)
#define SCAN_DECODE_US    (250 * 1000)

typedef struct
{
	LatticeGtkBackend          *backend;
	GObject                    *target;     /* session or QR login */
	AdwDialog                  *dialog;     /* weak */
	GtkWidget                  *picture;
	GtkWidget                  *status;
	GstElement                 *pipeline;
	GstElement                 *sink;
	guint                       poll_id;
	guint                       bus_id;
	gboolean                    zbar_element;
	gint64                      last_decode;
	GBytes                     *payload;    /* found: handed over on close */
} ScanCam;

/* Stops the camera; safe to call twice. */
static void
cam_stop(
	ScanCam *cam
){
	if (cam->poll_id != 0)
		g_source_remove(cam->poll_id);
	cam->poll_id = 0;
	if (cam->bus_id != 0)
		g_source_remove(cam->bus_id);
	cam->bus_id = 0;
	if (cam->pipeline != NULL)
		gst_element_set_state(cam->pipeline, GST_STATE_NULL);
	g_clear_object(&cam->sink);
	g_clear_object(&cam->pipeline);
	if (cam->picture != NULL)
		gtk_picture_set_paintable(GTK_PICTURE(cam->picture), NULL);
}

/* The dialog closed (found, cancelled or failed): stop, then deliver. */
static void
on_cam_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	ScanCam *cam = user_data;

	cam_stop(cam);
	if (cam->dialog != NULL)
		g_object_remove_weak_pointer(G_OBJECT(cam->dialog), (gpointer *)&cam->dialog);
	cam->dialog = NULL;
	cam->picture = NULL;
	if (cam->payload != NULL)
		deliver(cam->backend, cam->target, cam->payload, NULL);
	g_clear_pointer(&cam->payload, g_bytes_unref);
	g_clear_object(&cam->target);
	g_free(cam);
}

static void
cam_found(
	ScanCam *cam,
	GBytes  *payload
){
	if (cam->payload != NULL)
		return;
	cam->payload = g_bytes_ref(payload);
	cam_stop(cam);
	if (cam->dialog != NULL)
		adw_dialog_force_close(cam->dialog);
}

static void
cam_fail(
	ScanCam     *cam,
	const gchar *text
){
	cam_stop(cam);
	gtk_label_set_text(GTK_LABEL(cam->status), text);
}

/* zbar element messages and pipeline errors. */
static gboolean
on_cam_bus(
	GstBus     *bus,
	GstMessage *message,
	gpointer    user_data
){
	ScanCam *cam = user_data;

	if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ELEMENT)
	{
		const GstStructure *s = gst_message_get_structure(message);

		if (s != NULL && gst_structure_has_name(s, "barcode"))
		{
			const GValue *value = gst_structure_get_value(s, "symbol-bytes");
			GBytes *bytes = (value != NULL && G_VALUE_HOLDS(value, G_TYPE_BYTES)) ? g_value_get_boxed(value) : NULL;
			g_autoptr(GBytes) payload = NULL;

			payload = lattice_qr_payload_from_scanner(gst_structure_get_string(s, "type"), bytes, NULL);
			if (payload != NULL)
				cam_found(cam, payload);
		}
	}
	else if (GST_MESSAGE_TYPE(message) == GST_MESSAGE_ERROR)
	{
		g_autoptr(GError) error = NULL;

		gst_message_parse_error(message, &error, NULL);
		cam_fail(cam, "No camera could be opened. Scan from an image file instead.");
		g_message("camera: %s", error != NULL ? error->message : "unknown error");
		cam->bus_id = 0;
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

/* The newest frame: preview it and, without the zbar element, decode it. */
static gboolean
on_cam_poll(
	gpointer user_data
){
	ScanCam *cam = user_data;
	g_autoptr(GstSample) sample = NULL;
	GstVideoInfo info;
	GstVideoFrame frame;
	GstBuffer *buffer;
	GstCaps *caps;
	const guint8 *pixels;
	gsize stride;
	gsize size;
	gint64 now;

	sample = gst_app_sink_try_pull_sample(GST_APP_SINK(cam->sink), 0);
	if (sample == NULL)
		return G_SOURCE_CONTINUE;
	caps = gst_sample_get_caps(sample);
	buffer = gst_sample_get_buffer(sample);
	if (caps == NULL || buffer == NULL || !gst_video_info_from_caps(&info, caps) ||
	    GST_VIDEO_INFO_FORMAT(&info) != GST_VIDEO_FORMAT_GRAY8 ||
	    !gst_video_frame_map(&frame, &info, buffer, GST_MAP_READ))
		return G_SOURCE_CONTINUE;
	pixels = GST_VIDEO_FRAME_PLANE_DATA(&frame, 0);
	stride = (gsize)GST_VIDEO_FRAME_PLANE_STRIDE(&frame, 0);
	size = stride * (gsize)GST_VIDEO_INFO_HEIGHT(&info);
	{
		g_autoptr(GBytes) copy = g_bytes_new(pixels, size);
		g_autoptr(GdkTexture) texture = gdk_memory_texture_new(GST_VIDEO_INFO_WIDTH(&info),
		                                                       GST_VIDEO_INFO_HEIGHT(&info), GDK_MEMORY_G8, copy,
		                                                       stride);

		gtk_picture_set_paintable(GTK_PICTURE(cam->picture), GDK_PAINTABLE(texture));
	}
	now = g_get_monotonic_time();
	if (!cam->zbar_element && now - cam->last_decode >= SCAN_DECODE_US)
	{
		g_autoptr(GBytes) payload = NULL;

		cam->last_decode = now;
		payload = lattice_qr_decode_gray(pixels, size, (guint)GST_VIDEO_INFO_WIDTH(&info),
		                                 (guint)GST_VIDEO_INFO_HEIGHT(&info), (guint)stride, NULL);
		gst_video_frame_unmap(&frame);
		if (payload != NULL)
		{
			cam->poll_id = 0;
			cam_found(cam, payload);
			return G_SOURCE_REMOVE;
		}
		return G_SOURCE_CONTINUE;
	}
	gst_video_frame_unmap(&frame);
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

/* Builds and starts the pipeline; FALSE (and the reason shown) on failure. */
static gboolean
cam_start(
	ScanCam *cam
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *description = NULL;
	GstBus *bus;

	if (!gst_init_check(NULL, NULL, &error))
	{
		cam_fail(cam, "The camera is not available (GStreamer could not start).");
		return FALSE;
	}
	cam->zbar_element = zbar_element_usable();
	description = g_strdup_printf("autovideosrc ! videoconvert ! videoscale ! "
	                              "video/x-raw,format=GRAY8,width=640,height=480 ! %s"
	                              "appsink name=sink max-buffers=1 drop=true sync=false emit-signals=false",
	                              cam->zbar_element ? "zbar binary=true message=true cache=true ! " : "");
	cam->pipeline = gst_parse_launch(description, &error);
	if (cam->pipeline == NULL)
	{
		cam_fail(cam, "The camera pipeline could not be built (is gst-plugins-base installed?).");
		return FALSE;
	}
	gst_object_ref_sink(cam->pipeline);
	cam->sink = gst_bin_get_by_name(GST_BIN(cam->pipeline), "sink");
	if (cam->sink == NULL)
	{
		cam_fail(cam, "The camera pipeline has no sink.");
		return FALSE;
	}
	bus = gst_element_get_bus(cam->pipeline);
	cam->bus_id = gst_bus_add_watch(bus, on_cam_bus, cam);
	gst_object_unref(bus);
	if (gst_element_set_state(cam->pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		cam_fail(cam, "No camera could be opened. Scan from an image file instead.");
		return FALSE;
	}
	cam->poll_id = g_timeout_add(SCAN_POLL_MS, on_cam_poll, cam);
	return TRUE;
}

#endif /* LATTICE_HAVE_GST */

/**
 * lattice_gtk_scan_camera:
 * @self: the backend
 * @target: a #LatticeVerificationSession whose other side shows a QR
 *   code, or a #LatticeQrLogin
 *
 * "Scan with camera": a live preview until a code is read, the dialog
 * closed, or the camera fails.
 */
void
lattice_gtk_scan_camera(
	LatticeGtkBackend *self,
	GObject           *target
){
#ifdef LATTICE_HAVE_GST
	ScanCam *cam;
	GtkWidget *toolbar;
	GtkWidget *box;

	cam = g_new0(ScanCam, 1);
	cam->backend = self;
	cam->target = g_object_ref(target);
	cam->dialog = adw_dialog_new();
	g_object_set_data(G_OBJECT(cam->dialog), "lattice-camera", cam);
	adw_dialog_set_title(cam->dialog, "Scan their QR code");
	adw_dialog_set_content_width(cam->dialog, 680);
	g_object_add_weak_pointer(G_OBJECT(cam->dialog), (gpointer *)&cam->dialog);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(box, 18);
	gtk_widget_set_margin_end(box, 18);
	gtk_widget_set_margin_bottom(box, 18);
	cam->picture = gtk_picture_new();
	gtk_picture_set_content_fit(GTK_PICTURE(cam->picture), GTK_CONTENT_FIT_SCALE_DOWN);
	gtk_widget_set_size_request(cam->picture, 640, 480);
	gtk_box_append(GTK_BOX(box), cam->picture);
	cam->status = gtk_label_new("Hold the other device's code in front of the camera.");
	gtk_label_set_wrap(GTK_LABEL(cam->status), TRUE);
	gtk_box_append(GTK_BOX(box), cam->status);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
	adw_dialog_set_child(cam->dialog, toolbar);
	g_signal_connect(cam->dialog, "closed", G_CALLBACK(on_cam_closed), cam);
	adw_dialog_present(cam->dialog, self->window);
	(void)cam_start(cam);
#else
	(void)target;
	lattice_gtk_toast(self, "This build has no camera support (GStreamer); scan from an image file instead");
#endif
}

/*
 * lattice_gtk_scan_close:
 *
 * The window is being hidden: a running camera stops and its dialog goes
 * (the scan can be started again).
 */
void
lattice_gtk_scan_close(
	LatticeGtkBackend *self
){
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));

	if (dialog != NULL && g_object_get_data(G_OBJECT(dialog), "lattice-camera") != NULL)
		adw_dialog_force_close(dialog);
}
