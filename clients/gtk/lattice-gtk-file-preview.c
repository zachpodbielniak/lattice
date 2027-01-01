/* lattice-gtk-file-preview.c - reading a text file somebody sent
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A dialog with a file's text, Markdown, org and web pages formatted (a
 * button shows their source), or with the pages of a PDF
 * (lattice-gtk-document.c).  The file is downloaded when the dialog is
 * asked for, never before; the library decides which files have one and
 * makes their text safe (lattice_file_preview_render_async()).
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend *backend;
	GCancellable      *cancellable;
	GtkWidget         *stack;     /* "wait", "text", "failed" */
	GtkWidget         *page;      /* the "text" page's box */
	GtkWidget         *failed;
	GtkWidget         *source;    /* "Show source", hidden until there is a text */
	GtkWidget         *zoom;      /* the two zoom buttons, hidden without pages */
	GtkWidget         *pages;     /* a PDF's (nullable) */
	GBytes            *bytes;     /* the file, for the other way to show it */
	gchar             *mxc;
	gchar             *filename;
	gchar             *mimetype;
} Preview;

static void
preview_free(
	gpointer data
){
	Preview *preview = data;

	g_cancellable_cancel(preview->cancellable);
	g_object_unref(preview->cancellable);
	g_clear_pointer(&preview->bytes, g_bytes_unref);
	g_free(preview->mxc);
	g_free(preview->filename);
	g_free(preview->mimetype);
	g_free(preview);
}

/* The dialog's own state, or NULL when it closed while an answer was on its
 * way (the lock closes every dialog). */
static Preview *
preview_of(
	AdwDialog *dialog
){
	Preview *preview = g_object_get_data(G_OBJECT(dialog), "lattice-file-preview");

	return preview != NULL && !g_cancellable_is_cancelled(preview->cancellable) ? preview : NULL;
}

static void
fail(
	Preview      *preview,
	const GError *error
){
	adw_status_page_set_description(ADW_STATUS_PAGE(preview->failed), error->message);
	gtk_stack_set_visible_child_name(GTK_STACK(preview->stack), "failed");
}

static void
on_rendered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	Preview *preview = preview_of(dialog);
	g_autoptr(LatticeRichText) rich = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *mono = NULL;

	(void)source;
	if (preview == NULL)
		return;
	mono = lattice_config_get_string(lattice_app_get_config(preview->backend->app), "ui.monospace_font");
	rich = lattice_file_preview_render_finish(result, mono, &error);
	if (rich == NULL)
	{
		fail(preview, error);
		return;
	}
	while (gtk_widget_get_first_child(preview->page) != NULL)
		gtk_box_remove(GTK_BOX(preview->page), gtk_widget_get_first_child(preview->page));
	gtk_box_append(GTK_BOX(preview->page), lattice_gtk_rich_text_new(rich));
	gtk_widget_set_visible(preview->source, lattice_file_preview_is_formatted(preview->filename, preview->mimetype));
	if (lattice_rich_text_get_truncated(rich))
	{
		GtkWidget *note = gtk_label_new("There is more in the file than is shown here.");

		gtk_widget_add_css_class(note, "lattice-meta");
		gtk_label_set_wrap(GTK_LABEL(note), TRUE);
		gtk_box_append(GTK_BOX(preview->page), note);
	}
	gtk_stack_set_visible_child_name(GTK_STACK(preview->stack), "text");
}

/* "Show source" was turned on or off. */
static void
on_source_toggled(
	GtkToggleButton *button,
	gpointer         user_data
){
	AdwDialog *dialog = user_data;
	Preview *preview = preview_of(dialog);

	if (preview == NULL || preview->bytes == NULL)
		return;
	if (gtk_toggle_button_get_active(button))
		lattice_file_preview_render_source_async(preview->bytes, preview->filename, preview->mimetype,
		                                         preview->cancellable, on_rendered, g_object_ref(dialog));
	else
		lattice_file_preview_render_async(preview->bytes, preview->filename, preview->mimetype, preview->cancellable,
		                                  on_rendered, g_object_ref(dialog));
}

static void
on_opened(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	Preview *preview = preview_of(dialog);
	g_autoptr(LatticeDocument) document = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	document = lattice_document_open_finish(result, &error);
	if (preview == NULL)
		return;
	if (document == NULL)
	{
		fail(preview, error);
		return;
	}
	preview->pages = lattice_gtk_document_new(document);
	gtk_stack_add_named(GTK_STACK(preview->stack), preview->pages, "pages");
	gtk_stack_set_visible_child_name(GTK_STACK(preview->stack), "pages");
	gtk_widget_set_visible(preview->zoom, TRUE);
}

static void
on_zoom_out(
	GtkButton *button,
	gpointer   user_data
){
	Preview *preview = user_data;

	(void)button;
	lattice_gtk_document_zoom(preview->pages, 0.8);
}

static void
on_zoom_in(
	GtkButton *button,
	gpointer   user_data
){
	Preview *preview = user_data;

	(void)button;
	lattice_gtk_document_zoom(preview->pages, 1.25);
}

static void
on_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AdwDialog) dialog = user_data;
	Preview *preview = preview_of(dialog);
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (preview == NULL)
		return;
	if (bytes == NULL)
	{
		fail(preview, error);
		return;
	}
	if (lattice_document_is_supported(preview->filename, preview->mimetype, 0))
	{
		lattice_document_open_async(bytes, preview->cancellable, on_opened, g_steal_pointer(&dialog));
		return;
	}
	preview->bytes = g_bytes_ref(bytes);
	lattice_file_preview_render_async(bytes, preview->filename, preview->mimetype, preview->cancellable,
	                                  on_rendered, g_steal_pointer(&dialog));
}

static void
on_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	Preview *preview = user_data;

	(void)dialog;
	g_cancellable_cancel(preview->cancellable);
}

static void
on_save_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Preview *preview = user_data;

	(void)button;
	lattice_gtk_media_save_mxc(preview->backend, preview->mxc, preview->filename);
}

/**
 * lattice_gtk_file_preview_show:
 * @self: the backend
 * @mxc: the file
 * @filename: (nullable): its name
 * @mimetype: (nullable): its type
 *
 * Downloads a text file (lattice_file_preview_is_supported()) and shows
 * what it says.
 */
void
lattice_gtk_file_preview_show(
	LatticeGtkBackend *self,
	const gchar       *mxc,
	const gchar       *filename,
	const gchar       *mimetype
){
	AdwDialog *dialog;
	GtkWidget *view;
	GtkWidget *header;
	GtkWidget *save;
	GtkWidget *button;
	GtkWidget *scroller;
	GtkWidget *title;
	Preview *preview;

	if (self->window == NULL || mxc == NULL)
		return;
	preview = g_new0(Preview, 1);
	preview->backend = self;
	preview->cancellable = g_cancellable_new();
	preview->mxc = g_strdup(mxc);
	preview->filename = g_strdup(filename);
	preview->mimetype = g_strdup(mimetype);

	preview->page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_top(preview->page, 12);
	gtk_widget_set_margin_bottom(preview->page, 24);
	gtk_widget_set_margin_start(preview->page, 18);
	gtk_widget_set_margin_end(preview->page, 18);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), preview->page);
	/* a label takes the focus when it is clicked: that scrolls nowhere */
	gtk_viewport_set_scroll_to_focus(GTK_VIEWPORT(gtk_scrolled_window_get_child(GTK_SCROLLED_WINDOW(scroller))), FALSE);

	preview->failed = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(preview->failed), "text-x-generic-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(preview->failed), "No preview");
	preview->stack = gtk_stack_new();
	gtk_stack_set_hhomogeneous(GTK_STACK(preview->stack), FALSE);
	gtk_stack_add_named(GTK_STACK(preview->stack), adw_spinner_new(), "wait");
	gtk_stack_add_named(GTK_STACK(preview->stack), scroller, "text");
	gtk_stack_add_named(GTK_STACK(preview->stack), preview->failed, "failed");

	/* a stranger's name: text, never markup */
	title = adw_window_title_new(filename != NULL ? filename : "File", NULL);
	save = gtk_button_new_from_icon_name("folder-download-symbolic");
	gtk_widget_set_tooltip_text(save, "Save as\xe2\x80\xa6");
	g_signal_connect(save, "clicked", G_CALLBACK(on_save_clicked), preview);
	header = adw_header_bar_new();
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), title);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), save);
	preview->source = gtk_toggle_button_new();
	gtk_button_set_icon_name(GTK_BUTTON(preview->source), "text-x-generic-symbolic");
	gtk_widget_set_tooltip_text(preview->source, "Show source");
	gtk_widget_set_visible(preview->source, FALSE);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), preview->source);
	preview->zoom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_set_visible(preview->zoom, FALSE);
	button = gtk_button_new_from_icon_name("zoom-out-symbolic");
	gtk_widget_set_tooltip_text(button, "Smaller");
	g_signal_connect(button, "clicked", G_CALLBACK(on_zoom_out), preview);
	gtk_box_append(GTK_BOX(preview->zoom), button);
	button = gtk_button_new_from_icon_name("zoom-in-symbolic");
	gtk_widget_set_tooltip_text(button, "Larger");
	g_signal_connect(button, "clicked", G_CALLBACK(on_zoom_in), preview);
	gtk_box_append(GTK_BOX(preview->zoom), button);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), preview->zoom);
	view = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), preview->stack);

	dialog = adw_dialog_new();
	g_signal_connect(preview->source, "toggled", G_CALLBACK(on_source_toggled), dialog);
	adw_dialog_set_title(dialog, filename != NULL ? filename : "File");
	adw_dialog_set_content_width(dialog, 720);
	adw_dialog_set_content_height(dialog, 640);
	adw_dialog_set_child(dialog, view);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-file-preview", preview, preview_free);
	g_signal_connect(dialog, "closed", G_CALLBACK(on_closed), preview);
	adw_dialog_present(dialog, self->window);
	lattice_app_download_media_async(self->app, mxc, 0, 0, preview->cancellable, on_downloaded, g_object_ref(dialog));
}

/**
 * lattice_gtk_file_preview_show_newest:
 * @self: the backend
 * @timeline: (nullable): a room's messages
 *
 * /read: shows the newest text file of @timeline.
 */
void
lattice_gtk_file_preview_show_newest(
	LatticeGtkBackend *self,
	GListModel        *timeline
){
	g_autoptr(LatticeTimelineItem) item = NULL;

	if (timeline != NULL)
		item = lattice_file_preview_find_newest(timeline);
	if (item == NULL)
	{
		lattice_gtk_toast(self, "No text file to read here");
		return;
	}
	lattice_gtk_file_preview_show(self, lattice_timeline_item_get_media_mxc(item),
	                              lattice_timeline_item_get_media_filename(item),
	                              lattice_timeline_item_get_media_mimetype(item));
}
