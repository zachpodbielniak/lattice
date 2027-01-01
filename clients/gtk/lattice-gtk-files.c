/* lattice-gtk-files.c - the user's files: what a dialog gave, and saving
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A file chosen on a desktop is a path.  On Android it is a document that
 * another app holds: GTK has a GFile for it, with three limits that every
 * file dialog of lattice ran into there.
 *
 *   - g_file_get_path() answers with something that is no path, so files
 *     could not be sent, nor avatars set, nor chats exported.
 *   - Its functions need a thread that Java knows.  GIO's own worker
 *     threads are none: "Save as" crashed in one.
 *   - The dialog for saving does not take the suggested name.
 *
 * So what a dialog gave is fetched (lattice_gtk_file_fetch_async(): a path
 * to read it at) and what is saved is delivered
 * (lattice_gtk_file_deliver_async()), both on a thread of their own that
 * is made known to Java; and the dialog for saving is Android's own, asked
 * for with the name (lattice_gtk_file_save_async()).  On a desktop all of
 * them are GIO and GtkFileDialog.
 */

#include "lattice-gtk-private.h"

#ifdef __ANDROID__
/* not <gdk/android/gdkandroid.h>: GTK 4.24 does not install a header that
 * one includes, gdkandroidcontentfile.h; what is used of it is below */
#include <jni.h>
#define __GDKANDROID_H_INSIDE__
#include <gdk/android/gdkandroiddisplay.h>
#include <gdk/android/gdkandroidsurface.h>
#include <gdk/android/gdkandroidtoplevel.h>
#undef __GDKANDROID_H_INSIDE__

extern GFile *gdk_android_content_file_from_uri(jobject uri);

#define ACTIVITY_RESULT_OK (-1)

static JavaVM *java_vm;
#endif

/* ── a thread that may touch documents ───────────────────────────────── */

typedef struct
{
	GFile        *file;
	GInputStream *contents;  /* to deliver; else @file is fetched */
	GFile        *from;      /* @contents, as a file */
	gchar        *dir;       /* the fetched copy's */
} FileJob;

static void
file_job_free(
	gpointer data
){
	FileJob *job = data;

	g_clear_object(&job->file);
	g_clear_object(&job->contents);
	g_clear_object(&job->from);
	g_free(job->dir);
	g_free(job);
}

static void
file_job_run(
	GTask   *task,
	FileJob *job
){
	GError *error = NULL;

	if (job->contents == NULL && job->from == NULL)
	{
		gchar *path = lattice_file_fetch(job->file, &job->dir, &error);

		if (path != NULL)
			g_task_return_pointer(task, path, g_free);
		else
			g_task_return_error(task, error);
		return;
	}
	if (job->contents == NULL)
		job->contents = G_INPUT_STREAM(g_file_read(job->from, NULL, &error));
	if (job->contents != NULL && lattice_file_deliver(job->file, job->contents, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/*
 * file_thread:
 *
 * One job and gone.  GDK remembers per thread how Java knows it, so a
 * thread of a pool, attached for one job and detached after it, would be
 * remembered as attached for the next.
 */
static gpointer
file_thread(
	gpointer data
){
	GTask *task = data;
#ifdef __ANDROID__
	JNIEnv *env = NULL;

	if (java_vm == NULL || (*java_vm)->AttachCurrentThread(java_vm, &env, NULL) != JNI_OK)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "the file cannot be reached");
		g_object_unref(task);
		return NULL;
	}
#endif
	file_job_run(task, g_task_get_task_data(task));
	g_object_unref(task);
#ifdef __ANDROID__
	(*java_vm)->DetachCurrentThread(java_vm);
#endif
	return NULL;
}

static void
file_job_start(
	FileJob             *job,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(NULL, NULL, callback, user_data);

	g_task_set_task_data(task, job, file_job_free);
#ifdef __ANDROID__
	if (java_vm == NULL)
	{
		JNIEnv *env = gdk_android_display_get_env(gdk_display_get_default());

		if (env != NULL)
			(void)(*env)->GetJavaVM(env, &java_vm);
	}
#endif
	g_thread_unref(g_thread_new("lattice-files", file_thread, task));
}

/**
 * lattice_gtk_file_fetch_async:
 * @file: what a file dialog, a paste or a drop gave
 * @callback: (scope async): called on the main thread
 * @user_data: for @callback
 *
 * Finds a path to read @file at (lattice_file_fetch()).
 */
void
lattice_gtk_file_fetch_async(
	GFile               *file,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	FileJob *job = g_new0(FileJob, 1);

	job->file = g_object_ref(file);
	file_job_start(job, callback, user_data);
}

/**
 * lattice_gtk_file_fetch_finish:
 * @self: the backend
 * @result: the result
 * @error: return location for a #GError
 *
 * A copy is kept until the frontend closes, as a pasted image is: the
 * upload reads it later, and a retry reads it again.
 *
 * Returns: (transfer full) (nullable): the path
 */
gchar *
lattice_gtk_file_fetch_finish(
	LatticeGtkBackend  *self,
	GAsyncResult       *result,
	GError            **error
){
	FileJob *job = g_task_get_task_data(G_TASK(result));
	g_autofree gchar *path = g_task_propagate_pointer(G_TASK(result), error);

	if (path == NULL || job->dir == NULL)
		return g_steal_pointer(&path);
	if (self->window == NULL || self->closing)
	{
		/* nothing will read it */
		lattice_file_wipe_dir_async(job->dir, NULL, NULL, NULL);
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "lattice closes");
		return NULL;
	}
	lattice_gtk_keep_pasted_dir(self, g_steal_pointer(&job->dir));
	return g_steal_pointer(&path);
}

/**
 * lattice_gtk_file_deliver_async:
 * @file: where the user wants it
 * @bytes: (nullable): what to write there
 * @path: (nullable): or the file whose contents to write there
 * @callback: (scope async): called on the main thread
 * @user_data: for @callback
 *
 * Writes @bytes, or the file at @path, to @file (lattice_file_deliver()).
 */
void
lattice_gtk_file_deliver_async(
	GFile               *file,
	GBytes              *bytes,
	const gchar         *path,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	FileJob *job = g_new0(FileJob, 1);

	job->file = g_object_ref(file);
	if (bytes != NULL)
		job->contents = g_memory_input_stream_new_from_bytes(bytes);
	else
		job->from = g_file_new_for_path(path);
	file_job_start(job, callback, user_data);
}

/**
 * lattice_gtk_file_deliver_finish:
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: whether it was written
 */
gboolean
lattice_gtk_file_deliver_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* ── the dialog for saving ───────────────────────────────────────────── */

#ifdef __ANDROID__

/* NewStringUTF() takes a UTF-8 of its own, without emoji. */
static jstring
java_string(
	JNIEnv      *env,
	const gchar *text
){
	glong length = 0;
	g_autofree gunichar2 *utf16 = g_utf8_to_utf16(text, -1, NULL, &length, NULL);

	return utf16 != NULL ? (*env)->NewString(env, (const jchar *)utf16, (jsize)length) : NULL;
}

/* An exception left standing would end the app at the next call. */
static gboolean
java_threw(
	JNIEnv *env
){
	if (!(*env)->ExceptionCheck(env))
		return FALSE;
	(*env)->ExceptionDescribe(env);
	(*env)->ExceptionClear(env);
	return TRUE;
}

/* Android's "create a document" with @name filled in, or NULL. */
static jobject
save_intent(
	JNIEnv      *env,
	const gchar *name
){
	jclass klass = (*env)->FindClass(env, "android/content/Intent");
	jmethodID init;
	jmethodID category;
	jmethodID type;
	jmethodID extra;
	jobject intent;

	if (java_threw(env) || klass == NULL)
		return NULL;
	init = (*env)->GetMethodID(env, klass, "<init>", "(Ljava/lang/String;)V");
	category = (*env)->GetMethodID(env, klass, "addCategory", "(Ljava/lang/String;)Landroid/content/Intent;");
	type = (*env)->GetMethodID(env, klass, "setType", "(Ljava/lang/String;)Landroid/content/Intent;");
	extra = (*env)->GetMethodID(env, klass, "putExtra",
	                            "(Ljava/lang/String;Ljava/lang/String;)Landroid/content/Intent;");
	if (java_threw(env) || init == NULL || category == NULL || type == NULL || extra == NULL)
		return NULL;
	intent = (*env)->NewObject(env, klass, init, java_string(env, "android.intent.action.CREATE_DOCUMENT"));
	if (java_threw(env) || intent == NULL)
		return NULL;
	(void)(*env)->CallObjectMethod(env, intent, category, java_string(env, "android.intent.category.OPENABLE"));
	/* any type: with one, Android would add its extension to the name */
	(void)(*env)->CallObjectMethod(env, intent, type, java_string(env, "*/*"));
	(void)(*env)->CallObjectMethod(env, intent, extra, java_string(env, "android.intent.extra.TITLE"),
	                               java_string(env, name));
	return java_threw(env) ? NULL : intent;
}

static void
on_document_made(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	JNIEnv *env = gdk_android_display_get_env(gdk_display_get_default());
	GError *error = NULL;
	jint response = 0;
	jobject data = NULL;
	jobject uri = NULL;

	(*env)->PushLocalFrame(env, 8);
	if (!gdk_android_toplevel_launch_activity_for_result_finish(GDK_ANDROID_TOPLEVEL(source), result, &response, &data,
	                                                            &error))
	{
		g_task_return_error(task, error);
		(*env)->PopLocalFrame(env, NULL);
		return;
	}
	if (response == ACTIVITY_RESULT_OK && data != NULL)
	{
		jmethodID get_data = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, data), "getData",
		                                         "()Landroid/net/Uri;");

		if (!java_threw(env) && get_data != NULL)
			uri = (*env)->CallObjectMethod(env, data, get_data);
		if (java_threw(env))
			uri = NULL;
	}
	if (uri != NULL)
		g_task_return_pointer(task, gdk_android_content_file_from_uri(uri), g_object_unref);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no file was chosen");
	(*env)->PopLocalFrame(env, NULL);
}

#else

static void
on_save_dialog(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	GFile *file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, &error);

	if (file != NULL)
		g_task_return_pointer(task, file, g_object_unref);
	else
		g_task_return_error(task, error);
}

#endif

/**
 * lattice_gtk_file_save_async:
 * @self: the backend
 * @title: the dialog's title
 * @name: the file name to suggest
 * @callback: (scope async): called on the main thread
 * @user_data: for @callback
 *
 * Asks where to save something.
 */
void
lattice_gtk_file_save_async(
	LatticeGtkBackend   *self,
	const gchar         *title,
	const gchar         *name,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task = g_task_new(NULL, NULL, callback, user_data);
#ifdef __ANDROID__
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(self->window));
	JNIEnv *env = gdk_android_display_get_env(gdk_display_get_default());
	jobject intent;

	(void)title;
	(*env)->PushLocalFrame(env, 16);
	intent = save_intent(env, name);
	if (intent != NULL && GDK_IS_ANDROID_TOPLEVEL(surface))
		gdk_android_toplevel_launch_activity_for_result_async(GDK_ANDROID_TOPLEVEL(surface), intent, NULL,
		                                                      on_document_made, task);
	else
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_IO, "Android offers no place to save a file");
		g_object_unref(task);
	}
	(*env)->PopLocalFrame(env, NULL);
#else
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();

	gtk_file_dialog_set_title(dialog, title);
	gtk_file_dialog_set_initial_name(dialog, name);
	gtk_file_dialog_save(dialog, GTK_WINDOW(self->window), NULL, on_save_dialog, task);
#endif
}

/**
 * lattice_gtk_file_save_finish:
 * @result: the result
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): where to save it, or %NULL when the
 *   user chose no place
 */
GFile *
lattice_gtk_file_save_finish(
	GAsyncResult  *result,
	GError       **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * lattice_gtk_file_dialog_photos:
 * @dialog: a file dialog
 * @videos: films as well
 *
 * Only pictures can be chosen in @dialog.  On iOS that makes it the photos
 * of the phone instead of its files.
 */
void
lattice_gtk_file_dialog_photos(
	GtkFileDialog *dialog,
	gboolean       videos
){
	g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();

	gtk_file_filter_set_name(filter, videos ? "Photos and videos" : "Images");
	gtk_file_filter_add_mime_type(filter, "image/*");
	if (videos)
		gtk_file_filter_add_mime_type(filter, "video/*");
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
}

/**
 * lattice_gtk_file_dialog_avatar:
 * @dialog: a file dialog
 *
 * Only what can be a profile's, a room's or a space's picture can be chosen
 * in @dialog: the types the library takes, not every image (it refuses an
 * SVG).  A HEIC photo is among them, it is sent as a JPEG.  On iOS the
 * photos of the phone.
 */
void
lattice_gtk_file_dialog_avatar(
	GtkFileDialog *dialog
){
#ifdef LATTICE_GTK_IOS
	lattice_gtk_file_dialog_photos(dialog, FALSE);
#else
	static const gchar * const types[] = {
		"image/png", "image/jpeg", "image/gif", "image/webp", "image/heic", "image/heif"
	};
	g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
	g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
	guint i;

	gtk_file_filter_set_name(filter, "Pictures");
	for (i = 0; i < G_N_ELEMENTS(types); i++)
		gtk_file_filter_add_mime_type(filter, types[i]);
	g_list_store_append(filters, filter);
	gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
#endif
}
