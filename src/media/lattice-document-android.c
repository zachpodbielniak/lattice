/* lattice-document-android.c - a PDF read by Android's PdfRenderer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * android.graphics.pdf.PdfRenderer is the system's reader, updated with
 * Android, and it draws a page into a Bitmap.  It runs in lattice's own
 * process, as Android's picture decoder does: an app may not start
 * programs of its own, and the whole app is in Android's sandbox.  It
 * runs no scripts and follows no links.
 *
 * It has one page open at a time and belongs to no thread, so a lock goes
 * around every use.
 */

#include "media/lattice-document-private.h"

#ifdef __ANDROID__

#include <android/bitmap.h>
#include <dlfcn.h>
#include <jni.h>
#include <string.h>

typedef struct
{
	GMutex  lock;
	jobject renderer; /* global reference */
} Reader;

typedef jint (*GetJavaVms)(JavaVM **vms, jsize size, jsize *n);

/* JNI_GetCreatedJavaVMs(), which Android has for apps since 12 (the oldest
 * lattice runs on).  Looked up here: the library it is in belongs to the
 * system, and the packager takes one that is linked for a missing file. */
static GetJavaVms
get_java_vms(void)
{
	static gsize once = 0;
	static GetJavaVms found = NULL;

	if (g_once_init_enter(&once))
	{
		void *library = dlopen("libnativehelper.so", RTLD_NOW);

		if (library != NULL)
			found = (GetJavaVms)dlsym(library, "JNI_GetCreatedJavaVMs");
		g_once_init_leave(&once, 1);
	}
	return found;
}

/* Java for the calling thread; @attached: give it back with leave_java(). */
static JNIEnv *
enter_java(
	JavaVM   **vm,
	gboolean  *attached
){
	GetJavaVms get_vms = get_java_vms();
	JNIEnv *env = NULL;
	jsize n = 0;

	*attached = FALSE;
	if (get_vms == NULL || get_vms(vm, 1, &n) != JNI_OK || n < 1)
		return NULL;
	if ((**vm)->GetEnv(*vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK)
		return env;
	if ((**vm)->AttachCurrentThread(*vm, &env, NULL) != JNI_OK)
		return NULL;
	*attached = TRUE;
	return env;
}

static void
leave_java(
	JavaVM   *vm,
	gboolean  attached
){
	if (attached)
		(*vm)->DetachCurrentThread(vm);
}

/* Whether Java threw; what it threw is dropped.  @locked: (out) (nullable):
 * whether it was a SecurityException, a PDF with a password. */
static gboolean
threw(
	JNIEnv   *env,
	gboolean *locked
){
	jthrowable thrown = (*env)->ExceptionOccurred(env);
	jclass security;

	if (thrown == NULL)
		return FALSE;
	(*env)->ExceptionClear(env);
	if (locked != NULL)
	{
		security = (*env)->FindClass(env, "java/lang/SecurityException");
		*locked = security != NULL && (*env)->IsInstanceOf(env, thrown, security);
		(*env)->ExceptionClear(env);
	}
	return TRUE;
}

static jobject
open_page(
	JNIEnv  *env,
	jobject  renderer,
	guint    page
){
	jclass klass = (*env)->GetObjectClass(env, renderer);
	jmethodID method = (*env)->GetMethodID(env, klass, "openPage", "(I)Landroid/graphics/pdf/PdfRenderer$Page;");
	jobject opened;

	if (method == NULL)
		return NULL;
	opened = (*env)->CallObjectMethod(env, renderer, method, (jint)page);
	return threw(env, NULL) ? NULL : opened;
}

static gint
int_of(
	JNIEnv      *env,
	jobject      object,
	const gchar *name
){
	jclass klass = (*env)->GetObjectClass(env, object);
	jmethodID method = (*env)->GetMethodID(env, klass, name, "()I");
	gint n;

	if (method == NULL)
		return 0;
	n = (gint)(*env)->CallIntMethod(env, object, method);
	return threw(env, NULL) ? 0 : n;
}

static void
close_it(
	JNIEnv  *env,
	jobject  object
){
	jclass klass = (*env)->GetObjectClass(env, object);
	jmethodID method = (*env)->GetMethodID(env, klass, "close", "()V");

	if (method != NULL)
		(*env)->CallVoidMethod(env, object, method);
	(void)threw(env, NULL);
}

/* new PdfRenderer(ParcelFileDescriptor.fromFd(@fd)) */
static jobject
open_renderer(
	JNIEnv   *env,
	gint      fd,
	gboolean *locked
){
	jclass parcel = (*env)->FindClass(env, "android/os/ParcelFileDescriptor");
	jclass klass;
	jmethodID from;
	jmethodID make;
	jobject file;
	jobject renderer;

	if (parcel == NULL)
		return NULL;
	from = (*env)->GetStaticMethodID(env, parcel, "fromFd", "(I)Landroid/os/ParcelFileDescriptor;");
	klass = (*env)->FindClass(env, "android/graphics/pdf/PdfRenderer");
	if (from == NULL || klass == NULL)
		return NULL;
	make = (*env)->GetMethodID(env, klass, "<init>", "(Landroid/os/ParcelFileDescriptor;)V");
	/* a copy of ours, which the renderer closes */
	file = make != NULL ? (*env)->CallStaticObjectMethod(env, parcel, from, (jint)fd) : NULL;
	if (threw(env, NULL) || file == NULL)
		return NULL;
	renderer = (*env)->NewObject(env, klass, make, file);
	if (!threw(env, locked) && renderer != NULL)
		return renderer;
	close_it(env, file);
	return NULL;
}

gboolean
lattice_document_reader_open(
	gint            fd,
	GArray         *pages,
	gboolean       *more,
	gpointer       *state,
	GCancellable   *cancellable,
	GError        **error
){
	Reader *reader = NULL;
	JavaVM *vm = NULL;
	JNIEnv *env;
	jobject renderer = NULL;
	gboolean attached;
	gboolean locked = FALSE;
	gint total = 0;
	gint i;

	*state = NULL;
	env = enter_java(&vm, &attached);
	if (env == NULL || (*env)->PushLocalFrame(env, 32) != 0)
	{
		if (env != NULL)
			(void)threw(env, NULL);
		leave_java(vm, attached);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "Android's PDF reader is not there");
		return FALSE;
	}
	renderer = open_renderer(env, fd, &locked);
	(void)threw(env, NULL);
	if (renderer != NULL)
		total = int_of(env, renderer, "getPageCount");
	*more = total > LATTICE_DOCUMENT_MAX_PAGES;
	for (i = 0; i < MIN(total, LATTICE_DOCUMENT_MAX_PAGES) && !g_cancellable_is_cancelled(cancellable); i++)
	{
		LatticeDocumentPage size = { 595.0, 842.0, 0 };
		jobject page;

		if ((*env)->PushLocalFrame(env, 16) != 0)
		{
			(void)threw(env, NULL);
			break;
		}
		page = open_page(env, renderer, (guint)i);
		if (page != NULL)
		{
			gint width = int_of(env, page, "getWidth");
			gint height = int_of(env, page, "getHeight");

			if (width > 0 && height > 0 && width / height < 50 && height / width < 50)
			{
				size.width = width;
				size.height = height;
			}
			close_it(env, page);
		}
		(*env)->PopLocalFrame(env, NULL);
		g_array_append_val(pages, size);
	}
	if (renderer != NULL && pages->len > 0)
	{
		reader = g_new0(Reader, 1);
		g_mutex_init(&reader->lock);
		reader->renderer = (*env)->NewGlobalRef(env, renderer);
		*state = reader;
	}
	else if (renderer != NULL)
		close_it(env, renderer);
	(*env)->PopLocalFrame(env, NULL);
	leave_java(vm, attached);
	if (reader != NULL)
		return TRUE;
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;
	if (locked)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED,
		                    "This PDF has a password. Save it and open it in a PDF reader.");
	else
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This PDF is damaged");
	return FALSE;
}

/* Bitmap.createBitmap(width, height, ARGB_8888), all white */
static jobject
white_bitmap(
	JNIEnv *env,
	guint   width,
	guint   height
){
	jclass klass = (*env)->FindClass(env, "android/graphics/Bitmap");
	jclass config = klass != NULL ? (*env)->FindClass(env, "android/graphics/Bitmap$Config") : NULL;
	jfieldID field;
	jmethodID create;
	jmethodID erase;
	jobject bitmap;

	if (config == NULL)
		return NULL;
	field = (*env)->GetStaticFieldID(env, config, "ARGB_8888", "Landroid/graphics/Bitmap$Config;");
	create = (*env)->GetStaticMethodID(env, klass, "createBitmap",
	                                   "(IILandroid/graphics/Bitmap$Config;)Landroid/graphics/Bitmap;");
	erase = (*env)->GetMethodID(env, klass, "eraseColor", "(I)V");
	if (field == NULL || create == NULL || erase == NULL)
		return NULL;
	bitmap = (*env)->CallStaticObjectMethod(env, klass, create, (jint)width, (jint)height,
	                                        (*env)->GetStaticObjectField(env, config, field));
	if (threw(env, NULL) || bitmap == NULL)
		return NULL;
	(*env)->CallVoidMethod(env, bitmap, erase, (jint)-1);
	return threw(env, NULL) ? NULL : bitmap;
}

/* page.render(bitmap, null, null, RENDER_MODE_FOR_DISPLAY) */
static gboolean
draw_page(
	JNIEnv  *env,
	jobject  page,
	jobject  bitmap
){
	jclass klass = (*env)->GetObjectClass(env, page);
	jmethodID render = (*env)->GetMethodID(env, klass, "render",
	                                       "(Landroid/graphics/Bitmap;Landroid/graphics/Rect;Landroid/graphics/Matrix;I)V");

	if (render == NULL)
		return FALSE;
	(*env)->CallVoidMethod(env, page, render, bitmap, NULL, NULL, (jint)1);
	return !threw(env, NULL);
}

static GBytes *
bitmap_pixels(
	JNIEnv  *env,
	jobject  bitmap,
	guint    width,
	guint    height
){
	AndroidBitmapInfo info;
	void *pixels = NULL;
	guint8 *out;
	guint y;

	if (AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS || info.width != width ||
	    info.height != height || info.format != ANDROID_BITMAP_FORMAT_RGBA_8888 ||
	    AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS)
		return NULL;
	out = g_malloc((gsize)width * height * 4);
	for (y = 0; y < height; y++)
		memcpy(out + (gsize)y * width * 4, (guint8 *)pixels + (gsize)y * info.stride, (gsize)width * 4);
	(void)AndroidBitmap_unlockPixels(env, bitmap);
	return g_bytes_new_take(out, (gsize)width * height * 4);
}

GBytes *
lattice_document_reader_page(
	gint                        fd,
	gpointer                    state,
	guint                       page,
	const LatticeDocumentPage  *size,
	guint                      *width,
	guint                      *height,
	GCancellable               *cancellable,
	GError                    **error
){
	Reader *reader = state;
	GBytes *pixels = NULL;
	JavaVM *vm = NULL;
	JNIEnv *env;
	gboolean attached;

	(void)fd;
	(void)size;
	(void)cancellable;
	env = enter_java(&vm, &attached);
	if (env != NULL && (*env)->PushLocalFrame(env, 32) == 0)
	{
		jobject opened;

		g_mutex_lock(&reader->lock);
		opened = open_page(env, reader->renderer, page);
		if (opened != NULL)
		{
			jobject bitmap = white_bitmap(env, *width, *height);

			(void)threw(env, NULL);
			if (bitmap != NULL && draw_page(env, opened, bitmap))
				pixels = bitmap_pixels(env, bitmap, *width, *height);
			close_it(env, opened);
		}
		g_mutex_unlock(&reader->lock);
		(*env)->PopLocalFrame(env, NULL);
	}
	leave_java(vm, attached);
	if (pixels == NULL)
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "This page is damaged");
	return pixels;
}

void
lattice_document_reader_close(
	gpointer state
){
	Reader *reader = state;
	JavaVM *vm = NULL;
	JNIEnv *env;
	gboolean attached;

	env = enter_java(&vm, &attached);
	if (env != NULL)
	{
		close_it(env, reader->renderer);
		(*env)->DeleteGlobalRef(env, reader->renderer);
	}
	leave_java(vm, attached);
	g_mutex_clear(&reader->lock);
	g_free(reader);
}

/* Android shows pages; its reader has no words before Android 15. */
gchar *
lattice_document_read_text(
	GBytes        *data,
	GCancellable  *cancellable,
	GError       **error
){
	(void)data;
	(void)cancellable;
	g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "A PDF is shown as pages here, not as text");
	return NULL;
}

#endif /* __ANDROID__ */
