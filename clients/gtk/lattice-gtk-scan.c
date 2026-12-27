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
 *   camera       (GST=1) clients/lattice-scan-client.c, its frames the
 *                preview; dropped as soon as they are replaced
 */

#include "lattice-gtk-private.h"
#include "../lattice-scan-client.h"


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
on_file_fetched(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanFile *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = lattice_gtk_file_fetch_finish(s->backend, result, &error);
	g_autoptr(GFile) file = NULL;

	(void)source;
	if (path == NULL)
	{
		if (s->backend->window != NULL)
			lattice_gtk_toast(s->backend, error->message);
		scan_file_free(s);
		return;
	}
	file = g_file_new_for_path(path);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_SIZE "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
	                        G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL, on_file_info, s);
}

static void
on_file_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GFile) file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);

	if (file != NULL)
		lattice_gtk_file_fetch_async(file, on_file_fetched, user_data);
	else
		scan_file_free(user_data);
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

typedef struct
{
	LatticeGtkBackend *backend;
	GObject           *target;     /* session or QR login */
	AdwDialog         *dialog;     /* weak */
	GtkWidget         *picture;
	GtkWidget         *status;
	LatticeScanner    *scanner;
	GBytes            *payload;    /* found: handed over on close */
} ScanCam;

/* The dialog closed (found, cancelled or failed): stop, then deliver. */
static void
on_cam_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	ScanCam *cam = user_data;

	(void)dialog;
	g_clear_pointer(&cam->scanner, lattice_scanner_free);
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
on_cam_frame(
	GBytes   *gray,
	guint     width,
	guint     height,
	guint     stride,
	gpointer  user_data
){
	ScanCam *cam = user_data;
	g_autoptr(GdkTexture) texture = gdk_memory_texture_new((gint)width, (gint)height, GDK_MEMORY_G8, gray, stride);

	if (cam->picture != NULL)
		gtk_picture_set_paintable(GTK_PICTURE(cam->picture), GDK_PAINTABLE(texture));
}

static void
on_cam_done(
	GBytes      *payload,
	const gchar *why,
	gpointer     user_data
){
	ScanCam *cam = user_data;

	/* no picture of the code stays on screen */
	if (cam->picture != NULL)
		gtk_picture_set_paintable(GTK_PICTURE(cam->picture), NULL);
	if (payload == NULL)
	{
		gtk_label_set_text(GTK_LABEL(cam->status), why);
		return;
	}
	cam->payload = g_bytes_ref(payload);
	if (cam->dialog != NULL)
		adw_dialog_force_close(cam->dialog);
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
	/* the camera's picture as large as the screen lets it be */
	gtk_box_append(GTK_BOX(box), lattice_gtk_size_bin_new(cam->picture, 200, 640, 0.75));
	cam->status = gtk_label_new("Hold the other device's code in front of the camera.");
	gtk_label_set_wrap(GTK_LABEL(cam->status), TRUE);
	gtk_box_append(GTK_BOX(box), cam->status);
	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), lattice_gtk_dialog_scroller_new(box));
	adw_dialog_set_child(cam->dialog, toolbar);
	g_signal_connect(cam->dialog, "closed", G_CALLBACK(on_cam_closed), cam);
	adw_dialog_present(cam->dialog, self->window);
	cam->scanner = lattice_scanner_new(NULL, on_cam_frame, on_cam_done, cam);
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
