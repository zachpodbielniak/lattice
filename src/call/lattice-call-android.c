/* lattice-call-android.c - GStreamer and the camera of an Android phone
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An Android app has no GStreamer plugin directory: the plugins a call
 * needs are linked into it, and lattice_call_gst_init_internal() registers
 * them (libredroid-webrtc.h) along with two things of this file:
 *
 *   - "latticecamerasrc", a live source of I420 frames from the NDK's
 *     camera (libcamera2ndk, libmediandk).  It turns each frame upright:
 *     sensors lie sideways in a phone.  Ranked as a camera, so autovideosrc
 *     finds it; without a camera chosen it is the one on the screen's side;
 *   - a device provider that lists the front and the back camera.
 *
 * The microphone and the loudspeaker are GStreamer's OpenSL ES plugin; the
 * microphone is opened as one for conversation, for which phones have echo
 * cancelling and noise suppression.
 *
 * Elsewhere the file is gst_init_check() alone.
 */

#include "call/lattice-call-private.h"

#ifdef LATTICE_HAVE_CALLS

#ifndef __ANDROID__

/*
 * lattice_call_gst_init_internal:
 *
 * Starts GStreamer.  It scans its plugins the first time: worker threads
 * only.
 */
gboolean
lattice_call_gst_init_internal(
	GError **error
){
	return gst_init_check(NULL, NULL, error);
}

void
lattice_call_set_display_rotation(
	gint degrees
){
	(void)degrees;
}

#else /* __ANDROID__ */

#include <gst/base/gstpushsrc.h>
#include <gst/video/video.h>

#include <camera/NdkCameraManager.h>
#include <camera/NdkCameraDevice.h>
#include <media/NdkImageReader.h>

#include <libredroid-webrtc.h>

/* The most pixels a frame has: VP8 is encoded by the processor. */
#define CAMERA_MAX_PIXELS (960 * 720)
#define CAMERA_FPS        (30)
/* images the reader has in flight: one is read while the next one comes */
#define CAMERA_IMAGES     (3)

/* how far the screen is turned from the phone's natural position, set by
 * the frontend, read by the camera's thread */
static gint display_rotation = 0;

/**
 * lattice_call_set_display_rotation:
 * @degrees: 0, 90, 180 or 270: how far the screen's picture is turned from
 *   the phone's natural position (Android's Display.getRotation())
 *
 * Tells calls how the phone is held, so that the camera's picture is sent
 * upright.  Does nothing on other systems than Android.
 *
 * Since: 0.66.0
 */
void
lattice_call_set_display_rotation(
	gint degrees
){
	g_atomic_int_set(&display_rotation, ((degrees % 360) + 360) % 360);
}

/* ── the camera source ───────────────────────────────────────────────── */

#define LATTICE_TYPE_CAMERA_SRC (lattice_camera_src_get_type())
G_DECLARE_FINAL_TYPE(LatticeCameraSrc, lattice_camera_src, LATTICE, CAMERA_SRC, GstPushSrc)

struct _LatticeCameraSrc
{
	GstPushSrc parent_instance;

	gchar                          *camera_id;   /* NULL: the front one */
	ACameraManager                 *manager;
	ACameraDevice                  *device;
	AImageReader                   *reader;
	ANativeWindow                  *window;      /* the reader's own */
	ACaptureSessionOutput          *output;
	ACaptureSessionOutputContainer *outputs;
	ACameraOutputTarget            *target;
	ACaptureRequest                *request;
	ACameraCaptureSession          *session;
	gint                            orientation; /* the sensor's, degrees */
	gboolean                        front;

	GMutex     lock;
	GCond      cond;
	GstBuffer *frame;      /* the newest one, not taken yet */
	gint       frame_w;
	gint       frame_h;
	gboolean   flushing;
	gint       width;      /* the caps' */
	gint       height;
};

G_DEFINE_FINAL_TYPE(LatticeCameraSrc, lattice_camera_src, GST_TYPE_PUSH_SRC)

enum
{
	PROP_0,
	PROP_CAMERA_ID
};

static GstStaticPadTemplate camera_template = GST_STATIC_PAD_TEMPLATE("src", GST_PAD_SRC, GST_PAD_ALWAYS,
	GST_STATIC_CAPS("video/x-raw, format = (string) I420, width = (int) [ 2, 4096 ], height = (int) [ 2, 4096 ], "
	                "framerate = (fraction) [ 0/1, 60/1 ]"));

/*
 * turn_plane:
 *
 * Copies a plane of @w x @h samples, @step bytes apart in lines of @stride,
 * turned clockwise by @degrees.
 */
static void
turn_plane(
	guint8       *dst,
	gint          dst_stride,
	const guint8 *src,
	gint          stride,
	gint          step,
	gint          w,
	gint          h,
	gint          degrees
){
	gint out_w = degrees % 180 == 0 ? w : h;
	gint out_h = degrees % 180 == 0 ? h : w;
	const guint8 *origin;
	gint along;   /* one sample to the right in the output */
	gint down;    /* one line down in the output */
	gint x;
	gint y;

	switch (degrees)
	{
	case 90:
		origin = src + (gssize)(h - 1) * stride;
		along = -stride;
		down = step;
		break;
	case 180:
		origin = src + (gssize)(h - 1) * stride + (gssize)(w - 1) * step;
		along = -step;
		down = -stride;
		break;
	case 270:
		origin = src + (gssize)(w - 1) * step;
		along = stride;
		down = -step;
		break;
	default:
		origin = src;
		along = step;
		down = stride;
		break;
	}
	for (y = 0; y < out_h; y++)
	{
		const guint8 *p = origin + (gssize)y * down;
		guint8 *o = dst + (gssize)y * dst_stride;

		if (along == 1)
			memcpy(o, p, (gsize)out_w);
		else
			for (x = 0; x < out_w; x++, p += along)
				o[x] = *p;
	}
}

/* How far a frame is turned clockwise to be upright on the others' screens. */
static gint
frame_turn(
	LatticeCameraSrc *self
){
	gint rotation = g_atomic_int_get(&display_rotation);

	/* the front camera looks the other way, so the phone's turn counts the other way */
	return ((self->orientation + (self->front ? rotation : 360 - rotation)) % 360 + 360) % 360 / 90 * 90;
}

/* An image of the camera as an upright I420 buffer, or NULL. */
static GstBuffer *
buffer_from_image(
	LatticeCameraSrc *self,
	AImage           *image,
	gint             *out_w,
	gint             *out_h
){
	GstVideoFrame frame;
	GstVideoInfo info;
	GstBuffer *buffer;
	gint32 w = 0;
	gint32 h = 0;
	gint32 planes = 0;
	gint turn = frame_turn(self);
	gint i;

	if (AImage_getWidth(image, &w) != AMEDIA_OK || AImage_getHeight(image, &h) != AMEDIA_OK ||
	    AImage_getNumberOfPlanes(image, &planes) != AMEDIA_OK || planes != 3)
		return NULL;
	w &= ~1;
	h &= ~1;
	if (w < 2 || h < 2 || w > 4096 || h > 4096)
		return NULL;
	*out_w = turn % 180 == 0 ? w : h;
	*out_h = turn % 180 == 0 ? h : w;
	gst_video_info_set_format(&info, GST_VIDEO_FORMAT_I420, (guint)*out_w, (guint)*out_h);
	buffer = gst_buffer_new_allocate(NULL, GST_VIDEO_INFO_SIZE(&info), NULL);
	if (!gst_video_frame_map(&frame, &info, buffer, GST_MAP_WRITE))
	{
		gst_buffer_unref(buffer);
		return NULL;
	}
	for (i = 0; i < 3; i++)
	{
		gint pw = i == 0 ? w : w / 2;
		gint ph = i == 0 ? h : h / 2;
		guint8 *data = NULL;
		int length = 0;
		gint32 stride = 0;
		gint32 step = 0;

		if (AImage_getPlaneData(image, i, &data, &length) != AMEDIA_OK ||
		    AImage_getPlaneRowStride(image, i, &stride) != AMEDIA_OK ||
		    AImage_getPlanePixelStride(image, i, &step) != AMEDIA_OK || data == NULL || step < 1 ||
		    stride < (pw - 1) * step + 1 ||
		    (gint64)(ph - 1) * stride + (gint64)(pw - 1) * step + 1 > (gint64)length)
		{
			gst_video_frame_unmap(&frame);
			gst_buffer_unref(buffer);
			return NULL;
		}
		turn_plane(GST_VIDEO_FRAME_PLANE_DATA(&frame, i), GST_VIDEO_FRAME_PLANE_STRIDE(&frame, i), data, stride,
		           step, pw, ph, turn);
	}
	gst_video_frame_unmap(&frame);
	return buffer;
}

/* The reader has an image: on its own thread. */
static void
on_image(
	void         *context,
	AImageReader *reader
){
	LatticeCameraSrc *self = context;
	AImage *image = NULL;
	GstBuffer *buffer;
	gint w = 0;
	gint h = 0;

	if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || image == NULL)
		return;
	buffer = buffer_from_image(self, image, &w, &h);
	AImage_delete(image);
	if (buffer == NULL)
		return;
	g_mutex_lock(&self->lock);
	gst_clear_buffer(&self->frame);
	self->frame = buffer;
	self->frame_w = w;
	self->frame_h = h;
	g_cond_signal(&self->cond);
	g_mutex_unlock(&self->lock);
}

/* Another app took the camera, or the phone turned it off: the picture
 * stops, the call goes on. */
static void
on_disconnected(
	void          *context,
	ACameraDevice *device
){
	(void)context;
	(void)device;
	g_message("call: the camera was taken away");
}

static void
on_camera_error(
	void          *context,
	ACameraDevice *device,
	int            code
){
	(void)context;
	(void)device;
	g_message("call: the camera failed (%d)", code);
}

static void
on_session_event(
	void                  *context,
	ACameraCaptureSession *session
){
	(void)context;
	(void)session;
}

/* The orientation and side of camera @id, and the size nearest to what a
 * call sends. */
static gboolean
read_camera(
	ACameraManager *manager,
	const gchar    *id,
	gint           *orientation,
	gboolean       *front,
	gint           *width,
	gint           *height
){
	ACameraMetadata *metadata = NULL;
	ACameraMetadata_const_entry entry;
	guint32 i;

	if (ACameraManager_getCameraCharacteristics(manager, id, &metadata) != ACAMERA_OK)
		return FALSE;
	*orientation = 0;
	*front = FALSE;
	if (ACameraMetadata_getConstEntry(metadata, ACAMERA_SENSOR_ORIENTATION, &entry) == ACAMERA_OK && entry.count > 0)
		*orientation = entry.data.i32[0];
	if (ACameraMetadata_getConstEntry(metadata, ACAMERA_LENS_FACING, &entry) == ACAMERA_OK && entry.count > 0)
		*front = entry.data.u8[0] == ACAMERA_LENS_FACING_FRONT;
	if (width != NULL)
	{
		*width = 640;    /* every phone has it */
		*height = 480;
		if (ACameraMetadata_getConstEntry(metadata, ACAMERA_SCALER_AVAILABLE_STREAM_CONFIGURATIONS, &entry) == ACAMERA_OK)
			/* format, width, height, is-input */
			for (i = 0; i + 3 < entry.count; i += 4)
			{
				gint w = entry.data.i32[i + 1];
				gint h = entry.data.i32[i + 2];

				if (entry.data.i32[i] != AIMAGE_FORMAT_YUV_420_888 || entry.data.i32[i + 3] != 0 ||
				    w > 4096 || h > 4096 || w * h > CAMERA_MAX_PIXELS || w * h <= *width * *height || w > 2 * h)
					continue;
				*width = w;
				*height = h;
			}
	}
	ACameraMetadata_free(metadata);
	return TRUE;
}

/* The camera on the screen's side, else the first. */
static gchar *
default_camera(
	ACameraManager *manager
){
	ACameraIdList *list = NULL;
	gchar *found = NULL;
	gint i;

	if (ACameraManager_getCameraIdList(manager, &list) != ACAMERA_OK)
		return NULL;
	for (i = 0; i < list->numCameras; i++)
	{
		gint orientation;
		gboolean front;

		if (!read_camera(manager, list->cameraIds[i], &orientation, &front, NULL, NULL))
			continue;
		if (found != NULL && !front)
			continue;
		g_free(found);
		found = g_strdup(list->cameraIds[i]);
		if (front)
			break;
	}
	ACameraManager_deleteCameraIdList(list);
	return found;
}

/* Lets go of the camera; also after a start that failed half way. */
static gboolean
lattice_camera_src_stop(
	GstBaseSrc *src
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(src);

	if (self->session != NULL)
	{
		ACameraCaptureSession_stopRepeating(self->session);
		ACameraCaptureSession_close(self->session);
	}
	self->session = NULL;
	/* no callback comes after these two */
	g_clear_pointer(&self->device, ACameraDevice_close);
	if (self->reader != NULL)
		AImageReader_setImageListener(self->reader, NULL);
	g_clear_pointer(&self->request, ACaptureRequest_free);
	g_clear_pointer(&self->target, ACameraOutputTarget_free);
	g_clear_pointer(&self->outputs, ACaptureSessionOutputContainer_free);
	g_clear_pointer(&self->output, ACaptureSessionOutput_free);
	self->window = NULL;
	g_clear_pointer(&self->reader, AImageReader_delete);
	g_clear_pointer(&self->manager, ACameraManager_delete);
	g_mutex_lock(&self->lock);
	gst_clear_buffer(&self->frame);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

static gboolean
lattice_camera_src_start(
	GstBaseSrc *src
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(src);
	g_autofree gchar *id = NULL;
	ACameraDevice_StateCallbacks device_callbacks = { 0 };
	ACameraCaptureSession_stateCallbacks session_callbacks = { 0 };
	AImageReader_ImageListener listener = { 0 };
	const gchar *what = NULL;
	gint width = 0;
	gint height = 0;

	self->width = 0;
	self->height = 0;
	self->manager = ACameraManager_create();
	id = self->camera_id != NULL ? g_strdup(self->camera_id) : default_camera(self->manager);
	if (id == NULL || !read_camera(self->manager, id, &self->orientation, &self->front, &width, &height))
		what = "there is no camera";

	/* 1. The camera: fails without the permission, or when it is in use. */
	device_callbacks.context = self;
	device_callbacks.onDisconnected = on_disconnected;
	device_callbacks.onError = on_camera_error;
	if (what == NULL &&
	    (ACameraManager_openCamera(self->manager, id, &device_callbacks, &self->device) != ACAMERA_OK ||
	     self->device == NULL))
		what = "the camera could not be opened";

	/* 2. Where its images go. */
	listener.context = self;
	listener.onImageAvailable = on_image;
	if (what == NULL &&
	    (AImageReader_new(width, height, AIMAGE_FORMAT_YUV_420_888, CAMERA_IMAGES, &self->reader) != AMEDIA_OK ||
	     AImageReader_setImageListener(self->reader, &listener) != AMEDIA_OK ||
	     AImageReader_getWindow(self->reader, &self->window) != AMEDIA_OK))
		what = "no buffers for the camera's images";

	/* 3. The session that sends them there. */
	session_callbacks.context = self;
	session_callbacks.onClosed = on_session_event;
	session_callbacks.onReady = on_session_event;
	session_callbacks.onActive = on_session_event;
	if (what == NULL &&
	    (ACaptureSessionOutputContainer_create(&self->outputs) != ACAMERA_OK ||
	     ACaptureSessionOutput_create(self->window, &self->output) != ACAMERA_OK ||
	     ACaptureSessionOutputContainer_add(self->outputs, self->output) != ACAMERA_OK ||
	     ACameraDevice_createCaptureRequest(self->device, TEMPLATE_RECORD, &self->request) != ACAMERA_OK ||
	     ACameraOutputTarget_create(self->window, &self->target) != ACAMERA_OK ||
	     ACaptureRequest_addTarget(self->request, self->target) != ACAMERA_OK ||
	     ACameraDevice_createCaptureSession(self->device, self->outputs, &session_callbacks, &self->session) !=
	     ACAMERA_OK ||
	     ACameraCaptureSession_setRepeatingRequest(self->session, NULL, 1, &self->request, NULL) != ACAMERA_OK))
		what = "the camera could not be started";
	if (what != NULL)
	{
		GST_ELEMENT_ERROR(self, RESOURCE, OPEN_READ, ("%s", what), (NULL));
		lattice_camera_src_stop(src);
		return FALSE;
	}
	return TRUE;
}

static gboolean
lattice_camera_src_unlock(
	GstBaseSrc *src
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(src);

	g_mutex_lock(&self->lock);
	self->flushing = TRUE;
	g_cond_signal(&self->cond);
	g_mutex_unlock(&self->lock);
	return TRUE;
}

static gboolean
lattice_camera_src_unlock_stop(
	GstBaseSrc *src
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(src);

	g_mutex_lock(&self->lock);
	self->flushing = FALSE;
	g_mutex_unlock(&self->lock);
	return TRUE;
}

/* The caps come with the first frame (create()). */
static gboolean
lattice_camera_src_negotiate(
	GstBaseSrc *src
){
	(void)src;
	return TRUE;
}

static GstFlowReturn
lattice_camera_src_create(
	GstPushSrc  *src,
	GstBuffer  **out
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(src);
	GstBuffer *buffer;
	gint w;
	gint h;

	g_mutex_lock(&self->lock);
	while (self->frame == NULL && !self->flushing)
		g_cond_wait(&self->cond, &self->lock);
	if (self->flushing)
	{
		g_mutex_unlock(&self->lock);
		return GST_FLOW_FLUSHING;
	}
	buffer = g_steal_pointer(&self->frame);
	w = self->frame_w;
	h = self->frame_h;
	g_mutex_unlock(&self->lock);

	/* the first frame, or the phone was turned */
	if (w != self->width || h != self->height)
	{
		g_autoptr(GstCaps) caps = NULL;

		caps = gst_caps_new_simple("video/x-raw", "format", G_TYPE_STRING, "I420", "width", G_TYPE_INT, w,
		                           "height", G_TYPE_INT, h, "framerate", GST_TYPE_FRACTION, CAMERA_FPS, 1, NULL);
		if (!gst_base_src_set_caps(GST_BASE_SRC(src), caps))
		{
			gst_buffer_unref(buffer);
			return GST_FLOW_NOT_NEGOTIATED;
		}
		self->width = w;
		self->height = h;
	}
	*out = buffer;
	return GST_FLOW_OK;
}

static void
lattice_camera_src_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(object);

	if (prop_id != PROP_CAMERA_ID)
	{
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		return;
	}
	g_free(self->camera_id);
	self->camera_id = g_value_dup_string(value);
}

static void
lattice_camera_src_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	if (prop_id != PROP_CAMERA_ID)
	{
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
		return;
	}
	g_value_set_string(value, LATTICE_CAMERA_SRC(object)->camera_id);
}

static void
lattice_camera_src_finalize(
	GObject *object
){
	LatticeCameraSrc *self = LATTICE_CAMERA_SRC(object);

	g_free(self->camera_id);
	g_mutex_clear(&self->lock);
	g_cond_clear(&self->cond);
	G_OBJECT_CLASS(lattice_camera_src_parent_class)->finalize(object);
}

static void
lattice_camera_src_class_init(
	LatticeCameraSrcClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GstElementClass *element_class = GST_ELEMENT_CLASS(klass);
	GstBaseSrcClass *base_class = GST_BASE_SRC_CLASS(klass);

	object_class->set_property = lattice_camera_src_set_property;
	object_class->get_property = lattice_camera_src_get_property;
	object_class->finalize = lattice_camera_src_finalize;
	g_object_class_install_property(object_class, PROP_CAMERA_ID,
		g_param_spec_string("camera-id", "Camera", "Android's id of the camera; none: the front one", NULL,
		                    G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS));
	gst_element_class_add_static_pad_template(element_class, &camera_template);
	gst_element_class_set_static_metadata(element_class, "Android camera", "Source/Video/Hardware",
	                                      "Frames of a phone's camera, upright", "Zach Podbielniak");
	base_class->start = lattice_camera_src_start;
	base_class->stop = lattice_camera_src_stop;
	base_class->unlock = lattice_camera_src_unlock;
	base_class->unlock_stop = lattice_camera_src_unlock_stop;
	base_class->negotiate = lattice_camera_src_negotiate;
	GST_PUSH_SRC_CLASS(klass)->create = lattice_camera_src_create;
}

static void
lattice_camera_src_init(
	LatticeCameraSrc *self
){
	g_mutex_init(&self->lock);
	g_cond_init(&self->cond);
	gst_base_src_set_live(GST_BASE_SRC(self), TRUE);
	gst_base_src_set_format(GST_BASE_SRC(self), GST_FORMAT_TIME);
	gst_base_src_set_do_timestamp(GST_BASE_SRC(self), TRUE);
}

/* ── the cameras as devices ──────────────────────────────────────────── */

#define LATTICE_TYPE_CAMERA_DEVICE (lattice_camera_device_get_type())
G_DECLARE_FINAL_TYPE(LatticeCameraDevice, lattice_camera_device, LATTICE, CAMERA_DEVICE, GstDevice)

struct _LatticeCameraDevice
{
	GstDevice  parent_instance;
	gchar     *camera_id;
};

G_DEFINE_FINAL_TYPE(LatticeCameraDevice, lattice_camera_device, GST_TYPE_DEVICE)

static GstElement *
lattice_camera_device_create_element(
	GstDevice   *device,
	const gchar *name
){
	GstElement *source = gst_element_factory_make("latticecamerasrc", name);

	if (source != NULL)
		g_object_set(source, "camera-id", LATTICE_CAMERA_DEVICE(device)->camera_id, NULL);
	return source;
}

static void
lattice_camera_device_finalize(
	GObject *object
){
	g_free(LATTICE_CAMERA_DEVICE(object)->camera_id);
	G_OBJECT_CLASS(lattice_camera_device_parent_class)->finalize(object);
}

static void
lattice_camera_device_class_init(
	LatticeCameraDeviceClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_camera_device_finalize;
	GST_DEVICE_CLASS(klass)->create_element = lattice_camera_device_create_element;
}

static void
lattice_camera_device_init(
	LatticeCameraDevice *self
){
	(void)self;
}

#define LATTICE_TYPE_CAMERA_PROVIDER (lattice_camera_provider_get_type())
G_DECLARE_FINAL_TYPE(LatticeCameraProvider, lattice_camera_provider, LATTICE, CAMERA_PROVIDER, GstDeviceProvider)

struct _LatticeCameraProvider
{
	GstDeviceProvider parent_instance;
};

G_DEFINE_FINAL_TYPE(LatticeCameraProvider, lattice_camera_provider, GST_TYPE_DEVICE_PROVIDER)

/* The first camera of each side: a phone lists every lens and mix of lenses. */
static GList *
lattice_camera_provider_probe(
	GstDeviceProvider *provider
){
	ACameraManager *manager = ACameraManager_create();
	ACameraIdList *list = NULL;
	gboolean seen[2] = { FALSE, FALSE };
	GList *devices = NULL;
	gint i;

	(void)provider;
	if (ACameraManager_getCameraIdList(manager, &list) == ACAMERA_OK)
	{
		for (i = 0; i < list->numCameras; i++)
		{
			g_autoptr(GstCaps) caps = NULL;
			LatticeCameraDevice *device;
			gint orientation;
			gboolean front;

			if (!read_camera(manager, list->cameraIds[i], &orientation, &front, NULL, NULL) || seen[front ? 1 : 0])
				continue;
			seen[front ? 1 : 0] = TRUE;
			caps = gst_static_pad_template_get_caps(&camera_template);
			device = g_object_new(LATTICE_TYPE_CAMERA_DEVICE, "display-name", front ? "Front camera" : "Back camera",
			                      "device-class", "Video/Source", "caps", caps, NULL);
			device->camera_id = g_strdup(list->cameraIds[i]);
			devices = g_list_append(devices, gst_object_ref_sink(device));
		}
		ACameraManager_deleteCameraIdList(list);
	}
	ACameraManager_delete(manager);
	return devices;
}

static void
lattice_camera_provider_class_init(
	LatticeCameraProviderClass *klass
){
	GST_DEVICE_PROVIDER_CLASS(klass)->probe = lattice_camera_provider_probe;
	gst_device_provider_class_set_static_metadata(GST_DEVICE_PROVIDER_CLASS(klass), "Android cameras", "Source/Video",
	                                              "The front and the back camera", "Zach Podbielniak");
}

static void
lattice_camera_provider_init(
	LatticeCameraProvider *self
){
	(void)self;
}

/* ── starting GStreamer ──────────────────────────────────────────────── */

/* Any bin got an element: a microphone (autoaudiosrc makes it, out of
 * reach) is one for conversation, so that the phone takes the loudspeaker
 * out of it. */
static gboolean
on_element_added(
	GSignalInvocationHint *hint,
	guint                  n_values,
	const GValue          *values,
	gpointer               user_data
){
	GstElement *element = n_values > 1 ? g_value_get_object(&values[1]) : NULL;
	GstElementFactory *factory = element != NULL ? gst_element_get_factory(element) : NULL;

	(void)hint;
	(void)user_data;
	if (factory != NULL && g_strcmp0(GST_OBJECT_NAME(factory), "openslessrc") == 0)
		gst_util_set_object_arg(G_OBJECT(element), "preset", "voice-communication");
	return TRUE;
}

gboolean
lattice_call_gst_init_internal(
	GError **error
){
	static gsize done = 0;
	static gboolean ok = FALSE;

	if (g_once_init_enter(&done))
	{
		g_autoptr(GError) local_error = NULL;

		/* nothing to scan for, and no helper program that could */
		g_setenv("GST_REGISTRY_DISABLE", "yes", TRUE);
		gst_registry_fork_set_enabled(FALSE);
		ok = gst_init_check(NULL, NULL, &local_error);
		if (ok)
		{
			libredroid_webrtc_register();
			gst_element_register(NULL, "latticecamerasrc", GST_RANK_PRIMARY, LATTICE_TYPE_CAMERA_SRC);
			gst_device_provider_register(NULL, "latticecameraprovider", GST_RANK_PRIMARY,
			                             LATTICE_TYPE_CAMERA_PROVIDER);
			g_signal_add_emission_hook(g_signal_lookup("element-added", GST_TYPE_BIN), 0, on_element_added, NULL, NULL);
		}
		else
			g_warning("calls: GStreamer: %s", local_error->message);
		g_once_init_leave(&done, 1);
	}
	if (!ok)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "GStreamer could not be started");
	return ok;
}

#endif /* __ANDROID__ */

#else /* !LATTICE_HAVE_CALLS */

void
lattice_call_set_display_rotation(
	gint degrees
){
	(void)degrees;
}

#endif
