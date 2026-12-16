/* lattice-gtk-composer.c - the message composer
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A GtkTextView in a rounded frame with, around it:
 *
 *   - the reply/edit banner (LatticeChatController:reply-to / :editing,
 *     text from lattice_chat_controller_describe_mode());
 *   - the completion list above it (LatticeComposerCompletion: /commands,
 *     @mentions, :emoji:, #rooms), a revealer rather than a popover so it
 *     never steals focus from the text;
 *   - attachment chips (GtkFileDialog), the emoji chooser, the sticker
 *     picker (LatticeStickerStore) and Send.
 *
 * Keys: Enter sends and Shift+Enter breaks the line (composer.send_on_enter;
 * off, Ctrl+Enter sends); Up in an empty composer edits the last own
 * message; Escape closes completion, then leaves reply or edit mode;
 * Tab, Up and Down drive the completion list; Ctrl+G edits the draft in the
 * external editor (composer.editor, lattice_editor_edit_async()).
 *
 * What Send does is LatticeChatController's: commands, plugins, Markdown,
 * the local echo.  On TRUE the composer clears; on FALSE the text stays
 * and the error is a toast.  Drafts are kept per room in
 * LatticeDraftStore, saved on room switch and on quit.
 */

#include "lattice-gtk-private.h"

#ifdef LATTICE_HAVE_LIBSPELLING
#include <libspelling.h>
#endif

#include <glib/gstdio.h>
#include <string.h>

#define COMPLETION_ROWS (8)

/* ── text helpers ────────────────────────────────────────────────────── */

static gchar *
buffer_text(
	LatticeGtkChat *chat
){
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_bounds(chat->buffer, &start, &end);
	return gtk_text_buffer_get_text(chat->buffer, &start, &end, FALSE);
}

/* The cursor as a character offset, as LatticeComposerCompletion counts. */
static gint
cursor_offset(
	LatticeGtkChat *chat
){
	GtkTextIter iter;

	gtk_text_buffer_get_iter_at_mark(chat->buffer, &iter, gtk_text_buffer_get_insert(chat->buffer));
	return gtk_text_iter_get_offset(&iter);
}

/*
 * lattice_gtk_composer_set_text:
 *
 * Replaces the text and puts the cursor at the end, without opening
 * completion.
 */
void
lattice_gtk_composer_set_text(
	LatticeGtkChat *chat,
	const gchar    *text
){
	GtkTextIter end;

	chat->suppress_completion = TRUE;
	gtk_text_buffer_set_text(chat->buffer, text != NULL ? text : "", -1);
	gtk_text_buffer_get_end_iter(chat->buffer, &end);
	gtk_text_buffer_place_cursor(chat->buffer, &end);
	chat->suppress_completion = FALSE;
}

void
lattice_gtk_composer_focus(
	LatticeGtkChat *chat
){
	gtk_widget_grab_focus(GTK_WIDGET(chat->text));
}

/* ── completion ──────────────────────────────────────────────────────── */

static void
completion_hide(
	LatticeGtkChat *chat
){
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->completion_revealer), FALSE);
	chat->completion_active = -1;
}

static gboolean
completion_visible(
	LatticeGtkChat *chat
){
	return gtk_revealer_get_reveal_child(GTK_REVEALER(chat->completion_revealer)) &&
	       chat->completion_items != NULL && g_list_model_get_n_items(chat->completion_items) > 0;
}

/* Highlights row @index (the keyboard's choice, not a selection). */
static void
completion_set_active(
	LatticeGtkChat *chat,
	gint            index
){
	GtkListBoxRow *row;

	row = gtk_list_box_get_row_at_index(chat->completion_list, chat->completion_active);
	if (row != NULL)
		gtk_widget_remove_css_class(GTK_WIDGET(row), "lattice-completion-active");
	chat->completion_active = index;
	row = gtk_list_box_get_row_at_index(chat->completion_list, index);
	if (row != NULL)
		gtk_widget_add_css_class(GTK_WIDGET(row), "lattice-completion-active");
}

/* Inserts candidate @index through lattice_composer_completion_apply(). */
static void
completion_accept(
	LatticeGtkChat *chat,
	gint            index
){
	g_autoptr(LatticeCompletionItem) item = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *result = NULL;
	gint new_cursor;
	GtkTextIter iter;

	if (chat->completion_items == NULL || index < 0)
		return;
	item = g_list_model_get_item(chat->completion_items, (guint)index);
	if (item == NULL)
		return;
	text = buffer_text(chat);
	result = lattice_composer_completion_apply(text, cursor_offset(chat), item, &new_cursor);
	completion_hide(chat);
	if (result == NULL)
		return;
	chat->suppress_completion = TRUE;
	gtk_text_buffer_set_text(chat->buffer, result, -1);
	gtk_text_buffer_get_iter_at_offset(chat->buffer, &iter, new_cursor);
	gtk_text_buffer_place_cursor(chat->buffer, &iter);
	chat->suppress_completion = FALSE;
	lattice_gtk_composer_focus(chat);
}

static void
on_completion_activated(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	(void)box;
	completion_accept(user_data, gtk_list_box_row_get_index(row));
}

static GtkWidget *
completion_row(
	LatticeCompletionItem *item
){
	GtkWidget *box;
	GtkWidget *label;
	GtkWidget *detail;

	box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	label = gtk_label_new(lattice_completion_item_get_label(item));
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(box), label);
	if (lattice_completion_item_get_detail(item) != NULL)
	{
		detail = gtk_label_new(lattice_completion_item_get_detail(item));
		gtk_label_set_xalign(GTK_LABEL(detail), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
		gtk_widget_set_hexpand(detail, TRUE);
		gtk_widget_add_css_class(detail, "lattice-completion-detail");
		gtk_box_append(GTK_BOX(box), detail);
	}
	return box;
}

/*
 * completion_update:
 *
 * Asks the library what completes at the cursor and shows it.
 */
static void
completion_update(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	GtkWidget *child;
	guint n;
	guint i;

	if (chat->suppress_completion || chat->controller == NULL)
		return;
	text = buffer_text(chat);
	g_clear_object(&chat->completion_items);
	chat->completion_items = lattice_composer_completion_complete(chat->completion, text, cursor_offset(chat),
	                                                              COMPLETION_ROWS);
	while ((child = gtk_widget_get_first_child(GTK_WIDGET(chat->completion_list))) != NULL)
		gtk_list_box_remove(chat->completion_list, child);
	n = g_list_model_get_n_items(chat->completion_items);
	if (n == 0)
	{
		completion_hide(chat);
		return;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(chat->completion_items, i);

		gtk_list_box_append(chat->completion_list, completion_row(item));
	}
	chat->completion_active = -1;
	completion_set_active(chat, 0);
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->completion_revealer), TRUE);
}

/* ── the reply/edit banner ───────────────────────────────────────────── */

static void
banner_update(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;

	text = (chat->controller != NULL) ? lattice_chat_controller_describe_mode(chat->controller) : NULL;
	gtk_revealer_set_reveal_child(GTK_REVEALER(chat->banner_revealer), text != NULL);
	if (text == NULL)
		return;
	gtk_label_set_text(GTK_LABEL(chat->banner_label), text);
	gtk_image_set_from_icon_name(GTK_IMAGE(chat->banner_icon),
	                             lattice_chat_controller_get_editing(chat->controller) != NULL
	                             ? "document-edit-symbolic" : "mail-reply-sender-symbolic");
}

static void
on_mode_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	banner_update(user_data);
}

/*
 * lattice_gtk_composer_cancel:
 *
 * Escape: leaves edit mode (clearing the edited text) or reply mode.
 *
 * Returns: %TRUE if there was a mode to leave
 */
gboolean
lattice_gtk_composer_cancel(
	LatticeGtkChat *chat
){
	gboolean editing;

	if (chat->controller == NULL)
		return FALSE;
	editing = lattice_chat_controller_get_editing(chat->controller) != NULL;
	if (!editing && lattice_chat_controller_get_reply_to(chat->controller) == NULL)
		return FALSE;
	lattice_chat_controller_cancel(chat->controller);
	if (editing)
		lattice_gtk_composer_set_text(chat, "");
	return TRUE;
}

static void
on_banner_close(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_composer_cancel(user_data);
}

/* ── attachments ─────────────────────────────────────────────────────── */

static void chips_rebuild(LatticeGtkChat *chat);

/*
 * placeholder_update:
 *
 * With one attachment the text sent with it is its caption (spec v1.10),
 * and the placeholder says so; otherwise "Message <room>".
 */
static void
placeholder_update(
	LatticeGtkChat *chat
){
	if (chat->placeholder == NULL)
		return;
	if (chat->attachments->len == 1)
		gtk_label_set_text(GTK_LABEL(chat->placeholder), "Add a caption\xe2\x80\xa6");
	else
		gtk_label_set_text(GTK_LABEL(chat->placeholder),
		                   chat->room_placeholder != NULL ? chat->room_placeholder : "Message");
}

static void
on_chip_remove(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	guint index;

	chat = user_data;
	index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-index"));
	if (index < chat->attachments->len)
		g_ptr_array_remove_index(chat->attachments, index);
	chips_rebuild(chat);
}

/* whether @path names an image, by its name (no disk read) */
static gboolean
is_image_path(
	const gchar *path
){
	g_autofree gchar *type = g_content_type_guess(path, NULL, 0, NULL);
	g_autofree gchar *mime = type != NULL ? g_content_type_get_mime_type(type) : NULL;

	return mime != NULL && g_str_has_prefix(mime, "image/");
}

static void
on_chip_describe(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "lattice-index"));

	if (index < chat->attachments->len)
		lattice_gtk_ai_describe_attachment(chat, g_ptr_array_index(chat->attachments, index));
}

/* One chip per attachment: name, size, remove; an image alone, Describe. */
static void
chips_rebuild(
	LatticeGtkChat *chat
){
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(chat->chips)) != NULL)
		gtk_flow_box_remove(GTK_FLOW_BOX(chat->chips), child);
	for (i = 0; i < chat->attachments->len; i++)
	{
		const gchar *path = g_ptr_array_index(chat->attachments, i);
		g_autofree gchar *name = g_filename_display_basename(path);
		g_autofree gchar *size = NULL;
		g_autofree gchar *label_text = NULL;
		const guint64 *known = g_hash_table_lookup(chat->attachment_sizes, path);
		GtkWidget *chip;
		GtkWidget *label;
		GtkWidget *remove;

		/* the size was looked up off the UI thread (attach_checked()) */
		size = (known != NULL) ? lattice_text_format_size(*known) : g_strdup("\xe2\x80\xa6");
		label_text = g_strdup_printf("%s \xc2\xb7 %s", name, size);
		chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
		gtk_widget_add_css_class(chip, "lattice-attachment-chip");
		gtk_box_append(GTK_BOX(chip), gtk_image_new_from_icon_name("text-x-generic-symbolic"));
		label = gtk_label_new(label_text);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 32);
		gtk_box_append(GTK_BOX(chip), label);
		/* the caption of a lone image: AI can suggest one (alt text), when the room allows it */
		if (chat->attachments->len == 1 && is_image_path(path) && chat->backend->app != NULL &&
		    chat->room_id != NULL &&
		    lattice_ai_feature_allowed_in_room(lattice_app_get_ai(chat->backend->app),
		                                       LATTICE_AI_FEATURE_DESCRIBE_IMAGE, chat->room_id))
		{
			GtkWidget *describe = gtk_button_new_with_label("Describe");

			gtk_widget_add_css_class(describe, "flat");
			gtk_widget_set_tooltip_text(describe, "Suggest a caption (alt text) with AI; you edit it before sending");
			g_object_set_data(G_OBJECT(describe), "lattice-index", GUINT_TO_POINTER(i));
			g_signal_connect(describe, "clicked", G_CALLBACK(on_chip_describe), chat);
			gtk_box_append(GTK_BOX(chip), describe);
		}
		remove = gtk_button_new_from_icon_name("window-close-symbolic");
		gtk_widget_add_css_class(remove, "flat");
		gtk_widget_add_css_class(remove, "circular");
		gtk_widget_set_tooltip_text(remove, "Remove");
		g_object_set_data(G_OBJECT(remove), "lattice-index", GUINT_TO_POINTER(i));
		g_signal_connect(remove, "clicked", G_CALLBACK(on_chip_remove), chat);
		gtk_box_append(GTK_BOX(chip), remove);
		gtk_flow_box_append(GTK_FLOW_BOX(chat->chips), chip);
	}
	gtk_widget_set_visible(chat->chips, chat->attachments->len > 0);
	placeholder_update(chat);
}

static void
on_files_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GListModel) files = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	chat = user_data;
	files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, &error);
	if (files == NULL)
		return;
	for (i = 0; i < g_list_model_get_n_items(files); i++)
	{
		g_autoptr(GFile) file = g_list_model_get_item(files, i);
		g_autofree gchar *path = g_file_get_path(file);

		if (path != NULL)
			g_ptr_array_add(chat->attachments, g_steal_pointer(&path));
	}
	chips_rebuild(chat);
}

static void
on_attach_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	g_autoptr(GtkFileDialog) dialog = NULL;

	(void)button;
	chat = user_data;
	dialog = gtk_file_dialog_new();
	gtk_file_dialog_set_title(dialog, "Attach files");
	gtk_file_dialog_open_multiple(dialog, GTK_WINDOW(chat->backend->window), NULL, on_files_chosen, chat);
}

/* a file on its way into the strip: checked off the UI thread */
typedef struct
{
	LatticeGtkChat *chat;
	GWeakRef        alive;  /* the composer's text view */
	gchar          *path;
} AttachCheck;

static void
attach_check_free(
	AttachCheck *check
){
	g_weak_ref_clear(&check->alive);
	g_free(check->path);
	g_free(check);
}

static void
on_attach_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachCheck *check = user_data;
	g_autoptr(GtkWidget) alive = g_weak_ref_get(&check->alive);
	g_autoptr(GFileInfo) info = NULL;
	g_autoptr(GError) error = NULL;
	guint64 *size;

	info = g_file_query_info_finish(G_FILE(source), result, &error);
	if (alive == NULL)
	{
		attach_check_free(check);
		return;
	}
	if (info == NULL || g_file_info_get_file_type(info) != G_FILE_TYPE_REGULAR)
	{
		g_autofree gchar *name = g_filename_display_basename(check->path);
		g_autofree gchar *text = g_strdup_printf("%s is not a file that can be sent", name);

		lattice_gtk_toast(check->chat->backend, text);
		attach_check_free(check);
		return;
	}
	size = g_new(guint64, 1);
	*size = (guint64)g_file_info_get_size(info);
	g_hash_table_replace(check->chat->attachment_sizes, g_strdup(check->path), size);
	g_ptr_array_add(check->chat->attachments, g_steal_pointer(&check->path));
	chips_rebuild(check->chat);
	attach_check_free(check);
}

/* @path joins the strip once it is known to be a regular file (and its
 * size, for the chip), asked of the disk asynchronously */
static void
attach_checked(
	LatticeGtkChat *chat,
	const gchar    *path
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	AttachCheck *check;

	check = g_new0(AttachCheck, 1);
	check->chat = chat;
	g_weak_ref_init(&check->alive, chat->text);
	check->path = g_strdup(path);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE "," G_FILE_ATTRIBUTE_STANDARD_SIZE,
	                        G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL, on_attach_checked, check);
}

/*
 * lattice_gtk_composer_attach_path:
 *
 * Adds @path to the attachment strip once the disk says it is a regular
 * file (asked off the UI thread).
 */
void
lattice_gtk_composer_attach_path(
	LatticeGtkChat *chat,
	const gchar    *path
){
	if (path == NULL || *path == '\0')
		return;
	attach_checked(chat, path);
}

/* a pasted image's pixels, encoded and written on a worker thread */
typedef struct
{
	GBytes *rgba;
	gint    width;
	gint    height;
	gsize   stride;
	gchar  *path;    /* set by the worker */
} PasteJob;

static void
paste_job_free(
	gpointer data
){
	PasteJob *job = data;

	g_bytes_unref(job->rgba);
	g_free(job->path);
	g_free(job);
}

static void
paste_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	PasteJob *job = data;
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GDateTime) now = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *stamp = NULL;
	g_autofree gchar *name = NULL;
	GError *error = NULL;
	gconstpointer bytes;
	gsize size;

	(void)source;
	(void)cancellable;
	/* a memory texture of the downloaded pixels: safe off the UI thread */
	texture = gdk_memory_texture_new(job->width, job->height, GDK_MEMORY_R8G8B8A8, job->rgba, job->stride);
	png = gdk_texture_save_to_png_bytes(texture);
	if (png == NULL || g_bytes_get_size(png) == 0)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the pasted image could not be read");
		return;
	}
	dir = lattice_file_make_private_dir("lattice-paste", &error);
	if (dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	now = g_date_time_new_now_local();
	stamp = g_date_time_format(now, "%Y-%m-%d_%H-%M-%S");
	name = g_strdup_printf("pasted-image_%s.png", stamp);
	job->path = g_build_filename(dir, name, NULL);
	bytes = g_bytes_get_data(png, &size);
	if (!g_file_set_contents_full(job->path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
	{
		lattice_file_wipe_dir(dir);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_pointer(task, g_steal_pointer(&dir), g_free);
}

static void
on_pasted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachCheck *check = user_data;
	g_autoptr(GtkWidget) alive = g_weak_ref_get(&check->alive);
	PasteJob *job = g_task_get_task_data(G_TASK(result));
	g_autoptr(GError) error = NULL;
	gchar *dir;

	(void)source;
	dir = g_task_propagate_pointer(G_TASK(result), &error);
	if (dir == NULL)
	{
		if (alive != NULL)
			lattice_gtk_toast(check->chat->backend, error->message);
		attach_check_free(check);
		return;
	}
	if (alive == NULL)
	{
		/* the chat is gone: nothing will send it */
		lattice_file_wipe_dir_async(dir, NULL, NULL, NULL);
		g_free(dir);
		attach_check_free(check);
		return;
	}
	/* the directory lives as long as the frontend (backend->pasted_dirs):
	 * the pane may close while the upload still reads the file */
	lattice_gtk_keep_pasted_dir(check->chat->backend, dir);
	lattice_gtk_composer_attach_path(check->chat, job->path);
	attach_check_free(check);
}

/*
 * lattice_gtk_composer_attach_texture:
 *
 * A pasted or dropped image: its pixels copied here, then encoded as PNG
 * and written to a file of its own in a private directory (0700, made by
 * lattice_file_make_private_dir(); the file 0600) on a worker thread, then
 * attached.  The upload reads the file later, and a retry may read it
 * again, so the directory lives as long as the frontend, not the pane it
 * was pasted in (lattice_gtk_keep_pasted_dir()), and is wiped when the
 * frontend closes.
 */
gboolean
lattice_gtk_composer_attach_texture(
	LatticeGtkChat  *chat,
	GdkTexture      *texture,
	GError         **error
){
	g_autoptr(GdkTextureDownloader) downloader = NULL;
	g_autoptr(GTask) task = NULL;
	AttachCheck *check;
	PasteJob *job;

	if (texture == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "the pasted image could not be read");
		return FALSE;
	}
	job = g_new0(PasteJob, 1);
	job->width = gdk_texture_get_width(texture);
	job->height = gdk_texture_get_height(texture);
	downloader = gdk_texture_downloader_new(texture);
	gdk_texture_downloader_set_format(downloader, GDK_MEMORY_R8G8B8A8);
	job->rgba = gdk_texture_downloader_download_bytes(downloader, &job->stride);
	check = g_new0(AttachCheck, 1);
	check->chat = chat;
	g_weak_ref_init(&check->alive, chat->text);
	task = g_task_new(NULL, NULL, on_pasted, check);
	g_task_set_task_data(task, job, paste_job_free);
	g_task_run_in_thread(task, paste_thread);
	return TRUE;
}

/* Attaches the local files of a file list (each checked off the UI
 * thread); returns how many were local files. */
static guint
attach_files(
	LatticeGtkChat *chat,
	GSList         *files
){
	GSList *l;
	guint n = 0;

	for (l = files; l != NULL; l = l->next)
	{
		g_autofree gchar *path = g_file_get_path(G_FILE(l->data));

		if (path != NULL)
		{
			attach_checked(chat, path);
			n++;
		}
	}
	return n;
}

/*
 * Clipboard reads finish after the paste started, and the pane may have
 * closed (its chat freed) by then: each read holds a weak reference to
 * the chat (lattice_gtk_chat_weak_init()), never the bare pointer.
 */
static GWeakRef *
paste_ref_new(
	LatticeGtkChat *chat
){
	GWeakRef *ref = g_new0(GWeakRef, 1);

	lattice_gtk_chat_weak_init(chat, ref);
	return ref;
}

static void
paste_ref_free(
	GWeakRef *ref
){
	g_weak_ref_clear(ref);
	g_free(ref);
}

/* The chat @ref points at, if it and its widgets are still there. */
static LatticeGtkChat *
paste_ref_chat(
	GWeakRef *ref
){
	LatticeGtkChat *chat = lattice_gtk_chat_weak_get(ref);

	return chat != NULL && !chat->widgets_gone ? chat : NULL;
}

/* A paste that turned out to be no file and no image: the text, as GTK
 * would have pasted it. */
static void
on_paste_text(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autofree gchar *text = NULL;
	GWeakRef *ref = user_data;
	LatticeGtkChat *chat;

	text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);
	chat = paste_ref_chat(ref);
	if (text != NULL && chat != NULL)
		gtk_text_buffer_insert_at_cursor(chat->buffer, text, -1);
	paste_ref_free(ref);
}

static void
on_paste_files(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GWeakRef *ref = user_data;
	LatticeGtkChat *chat;
	const GValue *value;

	value = gdk_clipboard_read_value_finish(GDK_CLIPBOARD(source), result, NULL);
	chat = paste_ref_chat(ref);
	if (chat == NULL)
	{
		paste_ref_free(ref);
		return;
	}
	/* links (a browser's "Copy link" offers a URI list too) paste as
	 * text; the text read takes the reference over */
	if (value == NULL || attach_files(chat, g_value_get_boxed(value)) == 0)
		gdk_clipboard_read_text_async(GDK_CLIPBOARD(source), NULL, on_paste_text, ref);
	else
		paste_ref_free(ref);
}

static void
on_paste_texture(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GdkTexture) texture = NULL;
	g_autoptr(GError) error = NULL;
	GWeakRef *ref = user_data;
	LatticeGtkChat *chat;

	texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result, &error);
	chat = paste_ref_chat(ref);
	paste_ref_free(ref);
	if (chat == NULL)
		return;
	if (texture == NULL || !lattice_gtk_composer_attach_texture(chat, texture, &error))
		lattice_gtk_toast(chat->backend, error != NULL ? error->message : "the pasted image could not be read");
}

/*
 * on_paste_clipboard:
 *
 * Ctrl+V (and the context menu's Paste).  What the clipboard offers
 * decides, in this order:
 *   1. a file list (text/uri-list: a file manager's Copy): the files are
 *      attached; a list without local files (a copied link) is text;
 *   2. an image with no plain text beside it (a screenshot, a browser's
 *      "Copy Image"): attached as a PNG (an office suite's copied text
 *      also offers a picture of itself, and that is text);
 *   3. anything else: GTK pastes the text.
 */
static void
on_paste_clipboard(
	GtkTextView *view,
	gpointer     user_data
){
	LatticeGtkChat *chat = user_data;
	GdkClipboard *clipboard;
	GdkContentFormats *offered;
	g_autoptr(GdkContentFormats) formats = NULL;
	gboolean text;

	clipboard = gtk_widget_get_clipboard(GTK_WIDGET(view));
	offered = gdk_clipboard_get_formats(clipboard);
	formats = gdk_content_formats_union_deserialize_gtypes(gdk_content_formats_ref(offered));
	text = gdk_content_formats_contain_mime_type(offered, "text/plain") ||
	       gdk_content_formats_contain_mime_type(offered, "text/plain;charset=utf-8") ||
	       gdk_content_formats_contain_gtype(offered, G_TYPE_STRING);
	if (gdk_content_formats_contain_mime_type(offered, "text/uri-list") &&
	    gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST))
	{
		g_signal_stop_emission_by_name(view, "paste-clipboard");
		gdk_clipboard_read_value_async(clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL, on_paste_files,
		                               paste_ref_new(chat));
		return;
	}
	if (!text && gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE))
	{
		g_signal_stop_emission_by_name(view, "paste-clipboard");
		gdk_clipboard_read_texture_async(clipboard, NULL, on_paste_texture, paste_ref_new(chat));
	}
}

/* Files or an image dropped on the conversation. */
static gboolean
on_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;
	g_autoptr(GError) error = NULL;

	(void)target;
	(void)x;
	(void)y;
	if (chat->room_id == NULL)
		return FALSE;
	if (G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST))
		return attach_files(chat, g_value_get_boxed(value)) > 0;
	if (G_VALUE_HOLDS(value, GDK_TYPE_TEXTURE))
	{
		if (lattice_gtk_composer_attach_texture(chat, g_value_get_object(value), &error))
			return TRUE;
		lattice_gtk_toast(chat->backend, error->message);
	}
	return FALSE;
}

/*
 * lattice_gtk_composer_add_drop_target:
 *
 * Files (a file list) and images (a texture) dropped on @widget become
 * attachments.
 */
void
lattice_gtk_composer_add_drop_target(
	LatticeGtkChat *chat,
	GtkWidget      *widget
){
	GtkDropTarget *target;
	GType types[2];

	types[0] = GDK_TYPE_FILE_LIST;
	types[1] = GDK_TYPE_TEXTURE;
	target = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY);
	gtk_drop_target_set_gtypes(target, types, G_N_ELEMENTS(types));
	g_signal_connect(target, "drop", G_CALLBACK(on_drop), chat);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(target));
}

/* ── sending ─────────────────────────────────────────────────────────── */

/* the composer's text as a message (after any attachments) */
static void
send_text(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *feedback = NULL;
	g_autoptr(GError) error = NULL;
	gboolean blank;
	const gchar *p;

	text = buffer_text(chat);
	blank = TRUE;
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (!g_unichar_isspace(g_utf8_get_char(p)))
			blank = FALSE;
	}
	if (blank)
		return;
	completion_hide(chat);
	if (!lattice_chat_controller_send_text(chat->controller, text, &feedback, &error))
	{
		/* the text stays in the composer; "Send anyway" sends it again */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_gtk_unverified_confirm(chat, error->message, lattice_gtk_composer_send);
		else
			lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	lattice_gtk_composer_set_text(chat, "");
	lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
	if (feedback != NULL)
		lattice_gtk_toast(chat->backend, feedback);
}

/* ── send later ──────────────────────────────────────────────────────── */

/*
 * schedule_at:
 *
 * The composer's text, sent later at @at: prepared like a typed message
 * by liblattice (lattice_chat_controller_schedule_text()), kept on the
 * homeserver or by lattice.  The composer empties as after a send.
 */
static void
schedule_at(
	LatticeGtkChat *chat,
	GDateTime      *at
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autofree gchar *text = buffer_text(chat);
	g_autofree gchar *when = NULL;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;

	if (*g_strstrip(text) == '\0')
	{
		lattice_gtk_toast(chat->backend, "Write the message first, then choose when to send it");
		return;
	}
	completion_hide(chat);
	if (!lattice_chat_controller_schedule_text(chat->controller, text, g_date_time_to_unix(at) * 1000, &error))
	{
		lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	lattice_gtk_composer_set_text(chat, "");
	lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
	when = lattice_when_describe(at, now);
	line = g_strdup_printf("Scheduled for %s", when);
	lattice_gtk_toast(chat->backend, line);
}

/* A preset of the Send later menu: its "when" is on the button. */
static void
on_later_preset(
	GtkButton      *button,
	LatticeGtkChat *chat
){
	const gchar *spec = g_object_get_data(G_OBJECT(button), "lattice-when");
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autoptr(GError) error = NULL;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	if (!lattice_when_parse(spec, now, &at, NULL, &error))
	{
		lattice_gtk_toast(chat->backend, error->message);
		return;
	}
	schedule_at(chat, at);
}

/* The Send later menu's own time: "18:30", "fri 9:00", "2026-12-24 18:00". */
static void
on_later_custom(
	GtkEntry       *entry,
	LatticeGtkChat *chat
){
	g_autoptr(GDateTime) now = g_date_time_new_now_local();
	g_autoptr(GDateTime) at = NULL;
	g_autofree gchar *rest = NULL;
	g_autoptr(GError) error = NULL;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(entry), GTK_TYPE_POPOVER);

	if (!lattice_when_parse(gtk_editable_get_text(GTK_EDITABLE(entry)), now, &at, &rest, &error) ||
	    (rest != NULL && *rest != '\0'))
	{
		lattice_gtk_toast(chat->backend, error != NULL ? error->message
		                                               : "just the time here: the message is in the composer");
		return;
	}
	gtk_editable_set_text(GTK_EDITABLE(entry), "");
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	schedule_at(chat, at);
}

/* "Scheduled (N)": M-x scheduled-messages, as the keys run it. */
static void
on_scheduled_clicked(
	GtkButton      *button,
	LatticeGtkChat *chat
){
	(void)button;
	if (chat->backend->commands != NULL)
		lattice_commands_run(chat->backend->commands, "scheduled-messages");
}

/* The account's scheduled list changed: the button says how many. */
static void
on_scheduled_changed(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	GtkWidget *button = user_data;
	guint n = g_list_model_get_n_items(list);
	g_autofree gchar *label = g_strdup_printf("Scheduled (%u)", n);

	(void)position;
	(void)removed;
	(void)added;
	gtk_button_set_label(GTK_BUTTON(button), label);
	gtk_widget_set_visible(button, n > 0);
}

/**
 * lattice_gtk_composer_follow_scheduled:
 * @chat: a pane
 *
 * Points the "Scheduled (N)" button at the active account's list (after
 * a sign-in or an account switch; the pane calls it when a room opens).
 */
void
lattice_gtk_composer_follow_scheduled(
	LatticeGtkChat *chat
){
	GListModel *list;
	GListModel *old;

	if (chat->scheduled_button == NULL)
		return;
	list = lattice_app_get_scheduled_messages(chat->backend->app);
	old = g_object_get_data(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list");
	if (list == old)
		return;
	/* the button holds the list it follows; both go with the button */
	if (old != NULL)
		g_signal_handlers_disconnect_by_func(old, on_scheduled_changed, chat->scheduled_button);
	if (list != NULL)
		g_object_set_data_full(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list", g_object_ref(list),
		                       g_object_unref);
	else
		g_object_set_data(G_OBJECT(chat->scheduled_button), "lattice-scheduled-list", NULL);
	gtk_widget_set_visible(chat->scheduled_button, FALSE);
	if (list == NULL)
		return;
	g_signal_connect_object(list, "items-changed", G_CALLBACK(on_scheduled_changed), chat->scheduled_button, 0);
	on_scheduled_changed(list, 0, 0, 0, chat->scheduled_button);
}

/*
 * later_menu_button:
 *
 * The menu beside Send: in 30 minutes, in an hour, tomorrow at 9:00,
 * Monday at 9:00, or a time typed in (lattice_when_parse()).
 */
static GtkWidget *
later_menu_button(
	LatticeGtkChat *chat
){
	static const gchar *const presets[][2] = {
		{ "In 30 minutes", "30m" },
		{ "In an hour", "1h" },
		{ "Tomorrow at 9:00", "tomorrow 9:00" },
		{ "Monday at 9:00", "mon 9:00" },
	};
	GtkWidget *menu = gtk_menu_button_new();
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *title = gtk_label_new("Send later");
	GtkWidget *entry = gtk_entry_new();
	guint i;

	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "alarm-symbolic");
	gtk_widget_set_tooltip_text(menu, "Send later");
	gtk_widget_add_css_class(menu, "lattice-send-later");
	gtk_widget_add_css_class(menu, "flat");
	gtk_widget_set_valign(menu, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(menu, 6);
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(menu), GTK_ARROW_UP);
	gtk_widget_add_css_class(title, "heading");
	gtk_widget_set_halign(title, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(box), title);
	for (i = 0; i < G_N_ELEMENTS(presets); i++)
	{
		GtkWidget *b = gtk_button_new_with_label(presets[i][0]);

		gtk_widget_add_css_class(b, "flat");
		gtk_widget_set_halign(gtk_button_get_child(GTK_BUTTON(b)), GTK_ALIGN_START);
		g_object_set_data(G_OBJECT(b), "lattice-when", (gpointer)presets[i][1]);
		g_signal_connect(b, "clicked", G_CALLBACK(on_later_preset), chat);
		gtk_box_append(GTK_BOX(box), b);
	}
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), "Or: 18:30, fri 9:00, 2026-12-24 18:00");
	g_signal_connect(entry, "activate", G_CALLBACK(on_later_custom), chat);
	gtk_box_append(GTK_BOX(box), entry);
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
	return menu;
}

/*
 * AttachSend:
 * The attachments on their way out, one after another: liblattice looks
 * at each file on a worker thread, so the composer waits for each answer
 * here instead of on the disk.  @alive goes NULL with the composer.
 */
typedef struct
{
	LatticeGtkChat *chat;
	GWeakRef        alive;     /* the composer's text view */
	GPtrArray      *paths;     /* gchar*, the files when Send was pressed */
	guint           next;      /* the file being sent */
	gchar          *caption;   /* (nullable) one file with a caption */
	gboolean        single;    /* one file: the text is its caption */
} AttachSend;

static void
attach_send_free(
	AttachSend *send
){
	g_weak_ref_clear(&send->alive);
	g_ptr_array_unref(send->paths);
	g_free(send->caption);
	g_free(send);
}

static void on_attachment_sent(GObject *source, GAsyncResult *result, gpointer user_data);

static void
attach_send_next(
	AttachSend *send
){
	lattice_chat_controller_send_attachment_async(send->chat->controller, g_ptr_array_index(send->paths, send->next),
	                                              send->caption, NULL, on_attachment_sent, send);
}

static void
on_attachment_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachSend *send = user_data;
	g_autoptr(GtkWidget) alive = g_weak_ref_get(&send->alive);
	LatticeGtkChat *chat = send->chat;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error);
	/* the composer is gone, or shows another room now: nothing to update */
	if (alive == NULL || chat->controller != LATTICE_CHAT_CONTROLLER(source))
	{
		attach_send_free(send);
		return;
	}
	if (!ok && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		/* unverified sessions: keep what is left and ask first */
		chat->attachments_sending = FALSE;
		if (chat->attachments->len >= send->next)
			g_ptr_array_remove_range(chat->attachments, 0, send->next);
		chips_rebuild(chat);
		lattice_gtk_unverified_confirm(chat, error->message, lattice_gtk_composer_send);
		attach_send_free(send);
		return;
	}
	if (!ok)
		lattice_gtk_toast(chat->backend, error->message);
	if (send->single)
	{
		chat->attachments_sending = FALSE;
		if (ok)
		{
			g_ptr_array_set_size(chat->attachments, 0);
			chips_rebuild(chat);
			if (send->caption != NULL)
			{
				completion_hide(chat);
				lattice_gtk_composer_set_text(chat, "");
				lattice_app_set_typing(chat->backend->app, chat->room_id, FALSE);
			}
		}
		attach_send_free(send);
		return;
	}
	send->next++;
	if (send->next < send->paths->len)
	{
		attach_send_next(send);
		return;
	}
	chat->attachments_sending = FALSE;
	g_ptr_array_set_size(chat->attachments, 0);
	chips_rebuild(chat);
	attach_send_free(send);
	send_text(chat);
}

/*
 * send_now:
 *
 * Queues the attachments (each looked at off the UI thread), then hands
 * the text to the controller.  The text is cleared only when the
 * controller consumed it.
 */
static void
send_now(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	AttachSend *send;
	const gchar *p;
	guint i;

	if (chat->controller == NULL)
		return;
	if (chat->attachments_sending)
		return;
	if (chat->attachments->len == 0)
	{
		send_text(chat);
		return;
	}
	/*
	 * One attachment: what was typed is its caption (spec v1.10), one
	 * event, unless it is a command.  Several: each file on its own, then
	 * the text as a message.
	 */
	send = g_new0(AttachSend, 1);
	send->chat = chat;
	g_weak_ref_init(&send->alive, chat->text);
	send->paths = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; i < chat->attachments->len; i++)
		g_ptr_array_add(send->paths, g_strdup(g_ptr_array_index(chat->attachments, i)));
	text = buffer_text(chat);
	if (chat->attachments->len == 1 && text[0] != '/')
	{
		send->single = TRUE;
		for (p = text; *p != '\0'; p = g_utf8_next_char(p))
		{
			if (!g_unichar_isspace(g_utf8_get_char(p)))
			{
				send->caption = g_strdup(text);
				break;
			}
		}
	}
	chat->attachments_sending = TRUE;
	attach_send_next(send);
}

/*
 * lattice_gtk_composer_send:
 *
 * What the Send button does (also "Send anyway" after the unverified
 * session dialog).
 */
void
lattice_gtk_composer_send(
	LatticeGtkChat *chat
){
	send_now(chat);
}

static void
on_send_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	send_now(user_data);
	lattice_gtk_composer_focus(user_data);
}

/* ── emoji and stickers ──────────────────────────────────────────────── */

static void
on_emoji_insert(
	GtkEmojiChooser *chooser,
	const gchar     *text,
	gpointer         user_data
){
	LatticeGtkChat *chat;

	(void)chooser;
	chat = user_data;
	gtk_text_buffer_insert_at_cursor(chat->buffer, text, -1);
	lattice_gtk_composer_focus(chat);
}

static void
on_sticker_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat;
	LatticeSticker *sticker;
	g_autoptr(GError) error = NULL;
	GtkWidget *popover;

	chat = user_data;
	sticker = g_object_get_data(G_OBJECT(button), "lattice-sticker");
	popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	if (chat->controller != NULL && !lattice_chat_controller_send_sticker(chat->controller, sticker, &error))
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_gtk_unverified_confirm(chat, error->message, NULL);
		else
			lattice_gtk_toast(chat->backend, error->message);
	}
}

static void stickers_fill(LatticeGtkChat *chat);

/* the local packs are in: the picker (still there) is filled again */
static void
on_stickers_loaded(
	GtkWidget           *box,
	LatticeStickerStore *store
){
	LatticeGtkChat *chat = g_object_get_data(G_OBJECT(box), "lattice-chat");

	g_signal_handlers_disconnect_by_func(store, on_stickers_loaded, box);
	if (chat != NULL && chat->sticker_box == box)
		stickers_fill(chat);
}

/*
 * stickers_fill:
 *
 * The picker's content, built when it opens: the local packs of the
 * sticker store and the account's packs from the server (its own, the
 * room's, the rooms enabled everywhere: lattice_app_get_sticker_packs()),
 * a thumbnail button per sticker (local images decoded at thumbnail
 * size, remote ones fetched as mxc:// thumbnails), and per pack what may
 * be done with it (publish, offer everywhere).
 */
static void
stickers_fill(
	LatticeGtkChat *chat
){
	g_autoptr(GListModel) packs = NULL;
	LatticeStickerStore *store;
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(chat->sticker_box)) != NULL)
		gtk_box_remove(GTK_BOX(chat->sticker_box), child);
	packs = lattice_app_get_sticker_packs(chat->backend->app, chat->room_id, LATTICE_STICKER_USAGE_STICKER);
	store = lattice_app_get_stickers(chat->backend->app);
	if (!lattice_sticker_store_is_loaded(store))
	{
		/* read off the UI thread: filled again once the packs are in */
		g_object_set_data(G_OBJECT(chat->sticker_box), "lattice-chat", chat);
		g_signal_connect_object(store, "loaded", G_CALLBACK(on_stickers_loaded), chat->sticker_box,
		                        G_CONNECT_SWAPPED);
	}
	if (g_list_model_get_n_items(packs) == 0)
	{
		GtkWidget *empty = gtk_label_new(lattice_sticker_store_is_loaded(store)
		                                 ? "No sticker packs yet.\nImport one into ~/.local/share/lattice/stickers."
		                                 : "Loading sticker packs\xe2\x80\xa6");

		gtk_label_set_justify(GTK_LABEL(empty), GTK_JUSTIFY_CENTER);
		gtk_widget_add_css_class(empty, "dim-label");
		gtk_widget_set_margin_top(empty, 12);
		gtk_widget_set_margin_bottom(empty, 12);
		gtk_box_append(GTK_BOX(chat->sticker_box), empty);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
		GtkWidget *grid;
		guint j;

		gtk_box_append(GTK_BOX(chat->sticker_box), lattice_gtk_emote_pack_header(chat, pack));
		grid = gtk_flow_box_new();
		gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(grid), GTK_SELECTION_NONE);
		gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(grid), 5);
		for (j = 0; j < g_list_model_get_n_items(stickers); j++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, j);
			GtkWidget *button;
			GtkWidget *picture;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_STICKER) == 0)
				continue;
			picture = gtk_picture_new();
			gtk_widget_set_size_request(picture, 56, 56);
			/* both read and decoded off the UI thread */
			if (lattice_sticker_get_path(sticker) != NULL)
				lattice_gtk_media_load_file_picture(picture, lattice_sticker_get_path(sticker), 128);
			else if (lattice_sticker_get_url(sticker) != NULL)
				lattice_gtk_media_load_picture(chat->backend, picture, lattice_sticker_get_url(sticker), 56, 56);
			button = gtk_button_new();
			gtk_button_set_child(GTK_BUTTON(button), picture);
			gtk_widget_add_css_class(button, "flat");
			gtk_widget_set_tooltip_text(button, lattice_sticker_get_shortcode(sticker));
			g_object_set_data_full(G_OBJECT(button), "lattice-sticker", g_object_ref(sticker), g_object_unref);
			g_signal_connect(button, "clicked", G_CALLBACK(on_sticker_clicked), chat);
			gtk_flow_box_append(GTK_FLOW_BOX(grid), button);
		}
		gtk_box_append(GTK_BOX(chat->sticker_box), grid);
	}
}

static void
on_sticker_menu(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)pspec;
	if (gtk_menu_button_get_active(GTK_MENU_BUTTON(object)))
		stickers_fill(user_data);
}

/* ── the external editor (composer.editor, Ctrl+G) ───────────────────── */

/*
 * EditorJob: the editor may run for minutes, and the pane may close (its
 * chat freed by lattice_gtk_tiles_close()) meanwhile.  The job holds a
 * weak reference to the chat and a strong one to the backend, so an
 * editor exiting after the pane went still keeps the text as the room's
 * draft and touches no freed memory.
 */
typedef struct
{
	GWeakRef           chat;     /* LatticeGtkChat (lattice_gtk_chat_weak_init()) */
	LatticeGtkBackend *backend;  /* ref */
	gchar             *room_id;  /* the room the draft belongs to */
} EditorJob;

static void
editor_job_free(
	EditorJob *job
){
	g_weak_ref_clear(&job->chat);
	g_object_unref(job->backend);
	g_free(job->room_id);
	g_free(job);
}

/* The edited text kept as @room_id's draft (the pane is elsewhere or gone). */
static void
editor_keep_draft(
	LatticeGtkBackend *backend,
	const gchar       *room_id,
	const gchar       *text
){
	g_autoptr(GError) save_error = NULL;
	LatticeDraftStore *drafts;

	if (backend->app == NULL)
		return;
	drafts = lattice_app_get_drafts(backend->app);
	if (!lattice_draft_store_set(drafts, room_id, text, &save_error))
		lattice_gtk_toast(backend, save_error->message);
	else
	{
		lattice_draft_store_save_in_background(drafts);
		lattice_gtk_toast(backend, "The edited text was kept as that room's draft");
	}
}

static void
on_editor_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	EditorJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	LatticeGtkChat *chat;

	text = lattice_editor_edit_finish(result, &error);
	chat = lattice_gtk_chat_weak_get(&job->chat);
	/* the pane closed (or the window went) while the editor ran: the
	 * text is not lost, it becomes the room's draft */
	if (chat == NULL || chat->widgets_gone)
	{
		if (text != NULL && job->backend->window != NULL)
			editor_keep_draft(job->backend, job->room_id, text);
		editor_job_free(job);
		return;
	}
	if (text == NULL)
		lattice_gtk_toast(chat->backend, error->message);
	else if (g_strcmp0(chat->room_id, job->room_id) == 0)
		lattice_gtk_composer_set_text(chat, text);
	else
		/* the user moved on: the text becomes that room's draft */
		editor_keep_draft(chat->backend, job->room_id, text);
	gtk_widget_set_sensitive(GTK_WIDGET(chat->text), TRUE);
	editor_job_free(job);
}

/* Ctrl+G (vim) or C-c ' (doom, emacs): the draft goes to the external
 * editor and comes back. */
static void
edit_externally(
	LatticeGtkChat *chat
){
	EditorJob *job;
	g_autofree gchar *text = NULL;

	if (chat->room_id == NULL)
		return;
	job = g_new0(EditorJob, 1);
	lattice_gtk_chat_weak_init(chat, &job->chat);
	job->backend = g_object_ref(chat->backend);
	job->room_id = g_strdup(chat->room_id);
	text = buffer_text(chat);
	gtk_widget_set_sensitive(GTK_WIDGET(chat->text), FALSE);
	lattice_editor_edit_async(lattice_app_get_config(chat->backend->app), text, NULL, on_editor_done, job);
}

/**
 * lattice_gtk_composer_edit_externally:
 * @chat: the conversation
 *
 * The draft in the external editor (the edit-in-editor command).
 */
void
lattice_gtk_composer_edit_externally(
	LatticeGtkChat *chat
){
	edit_externally(chat);
}

/* ── the text view, spell-checked where libspelling is available ─────── */

#ifdef LATTICE_HAVE_LIBSPELLING
static void
on_spellcheck_option(
	LatticeConfig *config,
	const gchar   *key,
	gpointer       user_data
){
	LatticeGtkChat *chat = user_data;

	if (chat->spelling != NULL)
		spelling_text_buffer_adapter_set_enabled(SPELLING_TEXT_BUFFER_ADAPTER(chat->spelling),
		                                         lattice_config_get_boolean(config, "composer.spellcheck"));
}
#endif

/*
 * composer_view:
 *
 * The composer's text view.  With libspelling (SPELL=1, GTK_SPELLING) it
 * is a GtkSourceView on a GtkSourceBuffer (no highlighting, no style
 * scheme, so it looks like a plain text view) with libspelling's adapter:
 * misspelled words underlined, suggestions and "add to dictionary" in
 * the context menu, on while composer.spellcheck is.
 */
static GtkTextView *
composer_view(
	LatticeGtkChat *chat
){
#ifdef LATTICE_HAVE_LIBSPELLING
	GtkSourceBuffer *source;
	GtkWidget *view;
	SpellingTextBufferAdapter *adapter;
	LatticeConfig *config = lattice_app_get_config(chat->backend->app);

	source = gtk_source_buffer_new(NULL);
	gtk_source_buffer_set_highlight_syntax(source, FALSE);
	gtk_source_buffer_set_highlight_matching_brackets(source, FALSE);
	gtk_source_buffer_set_style_scheme(source, NULL);
	view = gtk_source_view_new_with_buffer(source);
	adapter = spelling_text_buffer_adapter_new(source, spelling_checker_get_default());
	g_object_unref(source);
	gtk_text_view_set_extra_menu(GTK_TEXT_VIEW(view), spelling_text_buffer_adapter_get_menu_model(adapter));
	gtk_widget_insert_action_group(view, "spelling", G_ACTION_GROUP(adapter));
	spelling_text_buffer_adapter_set_enabled(adapter, lattice_config_get_boolean(config, "composer.spellcheck"));
	g_clear_object(&chat->spelling);
	chat->spelling = G_OBJECT(adapter);
	/* disconnected in lattice_gtk_chat_free() */
	chat->spelling_id = g_signal_connect(config, "changed::composer.spellcheck", G_CALLBACK(on_spellcheck_option),
	                                     chat);
	return GTK_TEXT_VIEW(view);
#else
	(void)chat;
	return GTK_TEXT_VIEW(gtk_text_view_new());
#endif
}

/* ── keys ────────────────────────────────────────────────────────────── */

static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	LatticeGtkChat *chat;
	gboolean shift;
	gboolean ctrl;
	gboolean send_on_enter;

	(void)controller;
	(void)keycode;
	chat = user_data;
	shift = (state & GDK_SHIFT_MASK) != 0;
	ctrl = (state & GDK_CONTROL_MASK) != 0;

	/* the completion list has the keys while it shows */
	if (completion_visible(chat))
	{
		guint n = g_list_model_get_n_items(chat->completion_items);

		switch (keyval)
		{
		case GDK_KEY_Up:
			completion_set_active(chat, chat->completion_active <= 0 ? (gint)n - 1 : chat->completion_active - 1);
			return TRUE;
		case GDK_KEY_Down:
			completion_set_active(chat, (chat->completion_active + 1) % (gint)n);
			return TRUE;
		case GDK_KEY_Tab:
		case GDK_KEY_Return:
		case GDK_KEY_KP_Enter:
			if (!shift)
			{
				completion_accept(chat, MAX(chat->completion_active, 0));
				return TRUE;
			}
			break;
		case GDK_KEY_Escape:
			completion_hide(chat);
			return TRUE;
		default:
			break;
		}
	}

	/* C-g is keyboard-quit in doom and emacs (C-c ' edits there) */
	if (ctrl && (keyval == GDK_KEY_g || keyval == GDK_KEY_G) &&
	    lattice_keymap_get_profile(chat->backend->keymap) == LATTICE_KEYMAP_PROFILE_VIM)
	{
		edit_externally(chat);
		return TRUE;
	}
	switch (keyval)
	{
	case GDK_KEY_Return:
	case GDK_KEY_KP_Enter:
		send_on_enter = lattice_config_get_boolean(lattice_app_get_config(chat->backend->app),
		                                           "composer.send_on_enter");
		if ((send_on_enter && !shift && !ctrl) || (!send_on_enter && ctrl))
		{
			send_now(chat);
			return TRUE;
		}
		return FALSE;
	case GDK_KEY_Escape:
		return lattice_gtk_composer_cancel(chat);
	case GDK_KEY_Up:
		if (gtk_text_buffer_get_char_count(chat->buffer) == 0 && chat->controller != NULL)
		{
			g_autofree gchar *text = NULL;

			if (lattice_chat_controller_start_edit_last(chat->controller, &text))
			{
				lattice_gtk_composer_set_text(chat, text);
				return TRUE;
			}
		}
		return FALSE;
	default:
		return FALSE;
	}
}

/*
 * retag_pills:
 *
 * Every `@user:server` and `#alias:server` the library will send as a
 * pill (lattice_markdown_next_mention()) is drawn as one while typing:
 * a tinted, bold "lattice-pill" tag over the id.
 */
static void
retag_pills(
	LatticeGtkChat *chat
){
	GtkTextTag *tag;
	GtkTextIter start;
	GtkTextIter end;
	g_autofree gchar *text = NULL;
	gsize from = 0;
	gsize s;
	gsize e;

	tag = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(chat->buffer), "lattice-pill");
	if (tag == NULL)
		tag = gtk_text_buffer_create_tag(chat->buffer, "lattice-pill", "background", "rgba(53,132,228,0.22)",
		                                 "weight", PANGO_WEIGHT_BOLD, NULL);
	gtk_text_buffer_get_bounds(chat->buffer, &start, &end);
	gtk_text_buffer_remove_tag(chat->buffer, tag, &start, &end);
	text = gtk_text_buffer_get_text(chat->buffer, &start, &end, FALSE);
	while (lattice_markdown_next_mention(text, from, &s, &e))
	{
		gtk_text_buffer_get_iter_at_offset(chat->buffer, &start, (gint)g_utf8_pointer_to_offset(text, text + s));
		gtk_text_buffer_get_iter_at_offset(chat->buffer, &end, (gint)g_utf8_pointer_to_offset(text, text + e));
		gtk_text_buffer_apply_tag(chat->buffer, tag, &start, &end);
		from = e;
	}
}

static void
on_buffer_changed(
	GtkTextBuffer *buffer,
	gpointer       user_data
){
	LatticeGtkChat *chat;

	chat = user_data;
	if (chat->widgets_gone)
		return;
	retag_pills(chat);
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(buffer) == 0);
	completion_update(chat);
	/* typing notifications: debounced and gated by the library */
	if (chat->composer_bound && chat->room_id != NULL)
		lattice_app_set_typing(chat->backend->app, chat->room_id, gtk_text_buffer_get_char_count(buffer) > 0);
}

/* ── binding to a room ───────────────────────────────────────────────── */

/* the drafts file came in: an untouched composer shows the room's draft */
static void
on_drafts_loaded(
	GObject    *drafts,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkChat *chat = user_data;

	(void)pspec;
	g_signal_handler_disconnect(drafts, chat->drafts_loaded_id);
	chat->drafts_loaded_id = 0;
	if (!chat->composer_bound || chat->thread_root != NULL || chat->room_id == NULL ||
	    gtk_text_buffer_get_char_count(chat->buffer) != 0)
		return;
	lattice_gtk_composer_set_text(chat, lattice_draft_store_get(LATTICE_DRAFT_STORE(drafts), chat->room_id));
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(chat->buffer) == 0);
}

/*
 * lattice_gtk_composer_bind:
 *
 * Attaches the composer to the chat's open room: its controller's mode,
 * its commands, members and rooms for completion, its draft.
 */
void
lattice_gtk_composer_bind(
	LatticeGtkChat *chat
){
	LatticeApp *app;
	LatticeDraftStore *drafts;
	g_autofree gchar *placeholder = NULL;
	const gchar *title;

	app = chat->backend->app;
	lattice_chat_controller_update_completion(chat->controller, chat->completion);
	lattice_composer_completion_set_members(chat->completion, lattice_app_get_members(app, chat->room_id));
	lattice_composer_completion_set_rooms(chat->completion, G_LIST_MODEL(lattice_app_get_rooms(app)));
	lattice_composer_completion_set_emoji_enabled(chat->completion,
	                                              lattice_config_get_boolean(lattice_app_get_config(app),
	                                                                         "composer.emoji_completion"));
	chat->reply_notify_id = g_signal_connect(chat->controller, "notify::reply-to", G_CALLBACK(on_mode_changed), chat);
	chat->edit_notify_id = g_signal_connect(chat->controller, "notify::editing", G_CALLBACK(on_mode_changed), chat);
	banner_update(chat);

	title = adw_window_title_get_title(chat->title);
	if (chat->thread_root != NULL)
		placeholder = g_strdup("Reply in thread");
	else
		placeholder = g_strdup_printf("Message %s", title != NULL ? title : "");
	g_free(chat->room_placeholder);
	chat->room_placeholder = g_steal_pointer(&placeholder);
	placeholder_update(chat);

	drafts = lattice_app_get_drafts(app);
	chat->composer_bound = TRUE;
	/* drafts are the room's; a thread composer starts empty */
	lattice_gtk_composer_set_text(chat, chat->thread_root != NULL ? "" : lattice_draft_store_get(drafts, chat->room_id));
	/* the drafts file is still being read (off the UI thread): the
	 * room's draft comes in when it is */
	if (chat->thread_root == NULL && !lattice_draft_store_get_loaded(drafts) && chat->drafts_loaded_id == 0)
		chat->drafts_loaded_id = g_signal_connect(drafts, "notify::loaded", G_CALLBACK(on_drafts_loaded), chat);
	gtk_widget_set_visible(chat->placeholder, gtk_text_buffer_get_char_count(chat->buffer) == 0);
	completion_hide(chat);
}

/* stop waiting for the drafts file */
static void
drafts_wait_stop(
	LatticeGtkChat *chat
){
	if (chat->drafts_loaded_id != 0)
		g_signal_handler_disconnect(lattice_app_get_drafts(chat->backend->app), chat->drafts_loaded_id);
	chat->drafts_loaded_id = 0;
}

/*
 * lattice_gtk_composer_save_draft:
 *
 * Keeps what was typed as the room's draft and writes it on the I/O
 * thread; the composer stays as it is (the window is being hidden).  A
 * thread's composer keeps no draft (drafts are per room), and an edit in
 * progress is none.
 */
void
lattice_gtk_composer_save_draft(
	LatticeGtkChat *chat
){
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	LatticeDraftStore *drafts;

	if (!chat->composer_bound || chat->controller == NULL || chat->room_id == NULL || chat->thread_root != NULL)
		return;
	text = buffer_text(chat);
	if (lattice_chat_controller_get_editing(chat->controller) != NULL)
		g_clear_pointer(&text, g_free);
	drafts = lattice_app_get_drafts(chat->backend->app);
	if (!lattice_draft_store_set(drafts, chat->room_id, text, &error))
		g_warning("draft: %s", error->message);
	lattice_draft_store_save_in_background(drafts);
}

/*
 * lattice_gtk_composer_unbind:
 *
 * Keeps what was typed as the room's draft (saved now), and lets go of
 * the controller.
 */
void
lattice_gtk_composer_unbind(
	LatticeGtkChat *chat
){
	if (!chat->composer_bound || chat->controller == NULL || chat->room_id == NULL)
		return;
	lattice_gtk_composer_save_draft(chat);
	chat->composer_bound = FALSE;
	drafts_wait_stop(chat);
	if (chat->reply_notify_id != 0)
		g_signal_handler_disconnect(chat->controller, chat->reply_notify_id);
	if (chat->edit_notify_id != 0)
		g_signal_handler_disconnect(chat->controller, chat->edit_notify_id);
	chat->reply_notify_id = 0;
	chat->edit_notify_id = 0;

	lattice_gtk_composer_set_text(chat, "");
	if (!chat->widgets_gone)
		completion_hide(chat);
}

/* ── building ────────────────────────────────────────────────────────── */

static GtkWidget *
icon_button(
	const gchar *icon,
	const gchar *tooltip
){
	GtkWidget *button;

	button = gtk_button_new_from_icon_name(icon);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "circular");
	gtk_widget_set_valign(button, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(button, 6);
	gtk_widget_set_tooltip_text(button, tooltip);
	return button;
}

/*
 * lattice_gtk_composer_new:
 *
 * The composer, clamped to ui.chat_width like the transcript so the two
 * share a left edge.
 */
GtkWidget *
lattice_gtk_composer_new(
	LatticeGtkChat *chat
){
	GtkWidget *outer;
	GtkWidget *banner;
	GtkWidget *close;
	GtkWidget *scroller;
	GtkWidget *row;
	GtkWidget *frame;
	GtkWidget *overlay;
	GtkWidget *attach;
	GtkWidget *emoji;
	GtkWidget *chooser;
	GtkWidget *sticker;
	GtkWidget *sticker_popover;
	GtkWidget *sticker_scroller;
	GtkWidget *send;
	GtkEventController *keys;

	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	gtk_widget_set_margin_start(outer, LATTICE_GTK_ROW_MARGIN);
	gtk_widget_set_margin_end(outer, LATTICE_GTK_ROW_MARGIN);
	gtk_widget_set_margin_top(outer, 6);
	gtk_widget_set_margin_bottom(outer, 12);

	/* who is typing, right above the text (the header shows it too) */
	chat->typing_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->typing_label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->typing_label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(chat->typing_label, "lattice-typing");
	gtk_widget_set_margin_start(chat->typing_label, 12);
	chat->typing_revealer = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(chat->typing_revealer), GTK_REVEALER_TRANSITION_TYPE_CROSSFADE);
	gtk_revealer_set_child(GTK_REVEALER(chat->typing_revealer), chat->typing_label);
	gtk_accessible_update_property(GTK_ACCESSIBLE(chat->typing_label), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               "Typing", -1);
	gtk_box_append(GTK_BOX(outer), chat->typing_revealer);

	/* reply / edit banner */
	banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_add_css_class(banner, "lattice-composer-banner");
	chat->banner_icon = gtk_image_new_from_icon_name("mail-reply-sender-symbolic");
	gtk_box_append(GTK_BOX(banner), chat->banner_icon);
	chat->banner_label = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->banner_label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->banner_label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(chat->banner_label, TRUE);
	gtk_box_append(GTK_BOX(banner), chat->banner_label);
	close = gtk_button_new_from_icon_name("window-close-symbolic");
	gtk_widget_add_css_class(close, "flat");
	gtk_widget_add_css_class(close, "circular");
	gtk_widget_set_tooltip_text(close, "Cancel (Escape)");
	g_signal_connect(close, "clicked", G_CALLBACK(on_banner_close), chat);
	gtk_box_append(GTK_BOX(banner), close);
	chat->banner_revealer = gtk_revealer_new();
	gtk_revealer_set_child(GTK_REVEALER(chat->banner_revealer), banner);
	gtk_box_append(GTK_BOX(outer), chat->banner_revealer);

	/* completion, above the text */
	chat->completion_list = GTK_LIST_BOX(gtk_list_box_new());
	gtk_list_box_set_selection_mode(chat->completion_list, GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(chat->completion_list, TRUE);
	g_signal_connect(chat->completion_list, "row-activated", G_CALLBACK(on_completion_activated), chat);
	gtk_widget_add_css_class(GTK_WIDGET(chat->completion_list), "lattice-completion");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 260);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(chat->completion_list));
	chat->completion_revealer = gtk_revealer_new();
	gtk_revealer_set_transition_type(GTK_REVEALER(chat->completion_revealer),
	                                 GTK_REVEALER_TRANSITION_TYPE_SLIDE_UP);
	gtk_revealer_set_child(GTK_REVEALER(chat->completion_revealer), scroller);
	gtk_box_append(GTK_BOX(outer), chat->completion_revealer);

	/* attachment chips */
	chat->chips = gtk_flow_box_new();
	gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(chat->chips), GTK_SELECTION_NONE);
	gtk_widget_set_visible(chat->chips, FALSE);
	gtk_box_append(GTK_BOX(outer), chat->chips);

	/* the row: attach, text, emoji, stickers, send */
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
	attach = icon_button("list-add-symbolic", "Attach files");
	g_signal_connect(attach, "clicked", G_CALLBACK(on_attach_clicked), chat);
	gtk_box_append(GTK_BOX(row), attach);
	/* "New poll" and "Share location" (lattice-gtk-poll.c) */
	lattice_gtk_poll_composer_buttons(chat, row);

	chat->text = composer_view(chat);
	chat->buffer = g_object_ref(gtk_text_view_get_buffer(chat->text));
	gtk_text_view_set_wrap_mode(chat->text, GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(chat->text, 7);
	gtk_text_view_set_bottom_margin(chat->text, 7);
	gtk_text_view_set_left_margin(chat->text, 2);
	gtk_text_view_set_accepts_tab(chat->text, FALSE);
	gtk_widget_set_hexpand(GTK_WIDGET(chat->text), TRUE);
	g_signal_connect(chat->buffer, "changed", G_CALLBACK(on_buffer_changed), chat);
	/* Ctrl+V of files or an image attaches them (on_paste_clipboard) */
	g_signal_connect(chat->text, "paste-clipboard", G_CALLBACK(on_paste_clipboard), chat);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), chat);
	gtk_widget_add_controller(GTK_WIDGET(chat->text), keys);

	/*
	 * EXTERNAL, not AUTOMATIC: a scrollbar's own minimum height would make
	 * an empty composer two lines tall.  The text still scrolls (to the
	 * cursor) past max-content-height.
	 */
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 200);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(chat->text));

	/* a GtkTextView has no placeholder; a dim label sits over it */
	overlay = gtk_overlay_new();
	gtk_widget_set_valign(overlay, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(overlay, TRUE);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), scroller);
	chat->placeholder = gtk_label_new("Message");
	gtk_widget_add_css_class(chat->placeholder, "lattice-composer-placeholder");
	gtk_widget_set_halign(chat->placeholder, GTK_ALIGN_START);
	gtk_widget_set_valign(chat->placeholder, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_start(chat->placeholder, 2);
	/* one line, ellipsized: a GtkOverlay never makes an overlay narrower
	 * than its minimum width, and an unellipsized label's minimum is the
	 * whole "Message <room name>", which ran out of the box over the
	 * emoji and sticker buttons for a long room name */
	gtk_label_set_ellipsize(GTK_LABEL(chat->placeholder), PANGO_ELLIPSIZE_END);
	gtk_label_set_single_line_mode(GTK_LABEL(chat->placeholder), TRUE);
	gtk_widget_set_can_target(chat->placeholder, FALSE);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), chat->placeholder);

	frame = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(frame, "lattice-composer");
	gtk_widget_set_hexpand(frame, TRUE);
	gtk_box_append(GTK_BOX(frame), overlay);

	emoji = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(emoji), "face-smile-symbolic");
	gtk_widget_set_tooltip_text(emoji, "Emoji");
	gtk_widget_add_css_class(emoji, "flat");
	gtk_widget_set_valign(emoji, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(emoji, 3);
	chooser = gtk_emoji_chooser_new();
	g_signal_connect(chooser, "emoji-picked", G_CALLBACK(on_emoji_insert), chat);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(emoji), chooser);
	gtk_box_append(GTK_BOX(frame), emoji);

	sticker = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(sticker), "insert-image-symbolic");
	gtk_widget_set_tooltip_text(sticker, "Stickers");
	gtk_widget_add_css_class(sticker, "flat");
	gtk_widget_set_valign(sticker, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(sticker, 3);
	chat->sticker_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	sticker_scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sticker_scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(sticker_scroller), 360);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(sticker_scroller), TRUE);
	gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(sticker_scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sticker_scroller), chat->sticker_box);
	sticker_popover = gtk_popover_new();
	gtk_popover_set_child(GTK_POPOVER(sticker_popover), sticker_scroller);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(sticker), sticker_popover);
	/* the composer sits at the bottom of the window: the picker opens
	 * upwards, over the messages, never off the screen's bottom edge */
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(sticker), GTK_ARROW_UP);
	gtk_popover_set_position(GTK_POPOVER(sticker_popover), GTK_POS_TOP);
	g_signal_connect(sticker, "notify::active", G_CALLBACK(on_sticker_menu), chat);
	gtk_box_append(GTK_BOX(frame), sticker);
	gtk_box_append(GTK_BOX(row), frame);

	/* voice messages: the microphone button and the recording bar (GST=1) */
	lattice_gtk_voice_composer_button(chat, outer, row);

	/* send later: the menu, and how many wait (M-x scheduled-messages) */
	gtk_box_append(GTK_BOX(row), later_menu_button(chat));
	chat->scheduled_button = gtk_button_new_with_label("Scheduled");
	gtk_widget_add_css_class(chat->scheduled_button, "flat");
	gtk_widget_set_valign(chat->scheduled_button, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(chat->scheduled_button, 6);
	gtk_widget_set_tooltip_text(chat->scheduled_button, "Messages waiting to be sent later");
	gtk_widget_set_visible(chat->scheduled_button, FALSE);
	g_signal_connect(chat->scheduled_button, "clicked", G_CALLBACK(on_scheduled_clicked), chat);
	gtk_box_append(GTK_BOX(row), chat->scheduled_button);
	lattice_gtk_composer_follow_scheduled(chat);

	send = gtk_button_new_from_icon_name("go-up-symbolic");
	gtk_widget_add_css_class(send, "circular");
	gtk_widget_add_css_class(send, "suggested-action");
	gtk_widget_set_valign(send, GTK_ALIGN_END);
	gtk_widget_set_margin_bottom(send, 6);
	gtk_widget_set_margin_start(send, 4);
	gtk_widget_set_tooltip_text(send, "Send (Enter)");
	g_signal_connect(send, "clicked", G_CALLBACK(on_send_clicked), chat);
	gtk_box_append(GTK_BOX(row), send);
	gtk_box_append(GTK_BOX(outer), row);

	chat->composer_clamp = adw_clamp_new();
	adw_clamp_set_child(ADW_CLAMP(chat->composer_clamp), outer);
	return chat->composer_clamp;
}

/**
 * lattice_gtk_composer_get_text:
 * @chat: a pane
 *
 * Returns: (transfer full): the composer's text (ai-rephrase works on it)
 */
gchar *
lattice_gtk_composer_get_text(
	LatticeGtkChat *chat
){
	g_return_val_if_fail(chat != NULL, NULL);
	return buffer_text(chat);
}
