/* lattice-lrg-export.c - a room's messages into a file
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What is written is plaintext.  An encrypted room is refused by the library
 * until the user has been asked, in the library's words; an existing file is
 * never written over without asking.  With a daemon it is the daemon that
 * writes, as the same user on the same computer: the page says so, and a
 * path that is not a full one is made one here, not there.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	gchar                *room_id;
	gchar                *path;
	gboolean              path_typed;
	LatticeExportFormat   format;
	gint                  days;
	gboolean              media;
	gboolean              state;
	gboolean              busy;       /* nothing may be changed: it would not be what was checked */
	LatticeExportOptions *options;    /* of the one under way */
} Export;

static const gchar *formats[] = { "0", "1", "2", "3", NULL };
static const gchar *format_labels[] = {
	"Org (notes)", "JSON (Matrix events)", "HTML (a web page)", "Plain text (a line for each message)", NULL
};

static void
export_free(
	gpointer data
){
	Export *e = data;

	g_free(e->room_id);
	g_free(e->path);
	g_clear_object(&e->options);
	g_free(e);
}

/* The name that is offered, in the documents folder, until another is typed. */
static void
suggest_path(
	LatticeLrgForm *form
){
	Export *e = form->data;
	LatticeRoom *room = lattice_app_get_room(form->self->app, e->room_id);
	const gchar *folder = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
	g_autofree gchar *name = NULL;

	if (e->path_typed || room == NULL)
		return;
	name = lattice_room_export_suggest_filename(room, e->format);
	g_free(e->path);
	e->path = g_build_filename(folder != NULL ? folder : g_get_home_dir(), name, NULL);
}

static void
export_fill(
	LatticeLrgForm *form
){
	Export *e = form->data;
	LatticeRoom *room = lattice_app_get_room(form->self->app, e->room_id);
	g_autofree gchar *format = g_strdup_printf("%d", (gint)e->format);
	g_autofree gchar *days = g_strdup_printf("%d", e->days);
	LatticeLrgFormRow *row;
	guint i;

	if (room == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "The room is gone.", NULL);
		return;
	}
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, lattice_app_get_daemon_client(form->self->app) != NULL
	                           ? "Writes the messages lattice has loaded to one file that only you can read. The lattice daemon "
	                             "writes it, on this computer."
	                           : "Writes the messages lattice has loaded to one file that only you can read.", NULL);
	if (lattice_room_export_needs_confirmation(room))
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
		                           "This room is end-to-end encrypted, and the file is not. You are asked before it is written.", NULL);
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, NULL, "format", "Format", NULL, format);
	row->choices = g_strdupv((gchar **)formats);
	row->labels = g_strdupv((gchar **)format_labels);
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "days", "Days back", "0: everything that is loaded.", days)->draft = TRUE;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "media", "With the files",
	                           "Downloaded, decrypted, into a folder beside it.", e->media ? "true" : "false");
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "state", "With what happened to the room",
	                           "Who came and went, new names, encryption.", e->state ? "true" : "false");
	lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "path", "File", NULL, e->path)->draft = TRUE;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "choose:path", "Choose where\xe2\x80\xa6", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "export", e->busy ? "Writing\xe2\x80\xa6" : "Write it", NULL,
	                     "Export");
	for (i = 0; e->busy && i < form->rows->len; i++)
		((LatticeLrgFormRow *)g_ptr_array_index(form->rows, i))->enabled = FALSE;
}

static void run_export(LatticeLrgForm *form);

static void
stopped(
	LatticeLrgForm *form,
	const gchar    *text
){
	((Export *)form->data)->busy = FALSE;
	if (text != NULL)
		lattice_lrg_form_say(form, text);
	lattice_lrg_form_update(form);
}

static void
on_plaintext(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;
	Export *e = form->data;

	(void)self;
	if (yes && e->options != NULL)
	{
		e->busy = TRUE;
		lattice_export_options_set_confirmed(e->options, TRUE);
		run_export(form);
	}
	lattice_lrg_form_unref(form);
}

static void
on_exported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Export *e = form->data;
	g_autoptr(GError) error = NULL;
	guint n = 0;

	if (lattice_room_export_finish(LATTICE_ROOM(source), result, &n, &error))
	{
		g_autofree gchar *text = g_strdup_printf("%u events were written to %s", n, e->path);

		stopped(form, text);
	}
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && !form->closed)
	{
		stopped(form, NULL);
		lattice_lrg_ask_full(form, "Export plaintext?", error->message, "Export", on_plaintext, lattice_lrg_form_ref(form),
		                     (GDestroyNotify)lattice_lrg_form_unref);
	}
	else
		stopped(form, error->message);
	lattice_lrg_form_unref(form);
}

static void
run_export(
	LatticeLrgForm *form
){
	Export *e = form->data;
	LatticeRoom *room = lattice_app_get_room(form->self->app, e->room_id);

	if (room == NULL)
		stopped(form, "The room is gone");
	else
		lattice_room_export_async(room, e->format, e->path, e->options, NULL, on_exported, lattice_lrg_form_ref(form));
}

static void
on_replace(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;

	(void)self;
	if (yes)
	{
		((Export *)form->data)->busy = TRUE;
		run_export(form);
	}
	lattice_lrg_form_unref(form);
}

/* Whether there is such a file already. */
static void
on_looked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, NULL);

	if (info == NULL)
		run_export(form);
	else
	{
		stopped(form, NULL);
		if (!form->closed)
			lattice_lrg_ask_full(form, "Replace this file?", ((Export *)form->data)->path, "Replace", on_replace,
			                     lattice_lrg_form_ref(form), (GDestroyNotify)lattice_lrg_form_unref);
	}
	lattice_lrg_form_unref(form);
}

static void
export_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Export *e = form->data;

	/* typed before it began, given now */
	if (e->busy)
		return;
	if (strcmp(id, "format") == 0)
	{
		e->format = (LatticeExportFormat)CLAMP(atoi(value), 0, LATTICE_EXPORT_FORMAT_TEXT);
		suggest_path(form);
	}
	else if (strcmp(id, "days") == 0)
		e->days = CLAMP(atoi(value), 0, 36500);
	else if (strcmp(id, "media") == 0)
		e->media = strcmp(value, "true") == 0;
	else if (strcmp(id, "state") == 0)
		e->state = strcmp(value, "true") == 0;
	else if (strcmp(id, "path") == 0)
	{
		g_autofree gchar *path = lattice_path_expand(value);

		g_free(e->path);
		e->path = g_canonicalize_filename(path != NULL ? path : "", NULL);
		e->path_typed = *value != '\0';
		suggest_path(form);
	}
	lattice_lrg_form_update(form);
}

static void
export_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Export *e = form->data;
	g_autoptr(GFile) file = NULL;

	if (strcmp(id, "export") != 0 || e->busy || e->path == NULL)
		return;
	g_clear_object(&e->options);
	e->options = lattice_export_options_new();
	lattice_export_options_set_include_media(e->options, e->media);
	lattice_export_options_set_include_state(e->options, e->state);
	if (e->days > 0)
		lattice_export_options_set_since(e->options, g_get_real_time() / 1000 - (gint64)e->days * 86400 * 1000);
	e->busy = TRUE;
	file = g_file_new_for_path(e->path);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, G_PRIORITY_DEFAULT, NULL,
	                        on_looked, lattice_lrg_form_ref(form));
	lattice_lrg_form_update(form);
}

static const LatticeLrgFormFuncs export_funcs = {
	.name = "export", .fill = export_fill, .set = export_set, .act = export_act
};

/* @arguments: what followed /export, or NULL; it fills the page in, and the page writes. */
void
lattice_lrg_open_export(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *arguments
){
	LatticeRoom *room = room_id != NULL ? lattice_app_get_room(self->app, room_id) : NULL;
	g_autofree gchar *title = NULL;
	Export *e;
	LatticeLrgForm *form;

	if (room == NULL)
	{
		lattice_lrg_set_status(self, "Open a room first");
		return;
	}
	e = g_new0(Export, 1);
	e->room_id = g_strdup(room_id);
	e->state = TRUE;
	if (arguments != NULL && *arguments != '\0')
	{
		g_autoptr(GError) error = NULL;
		g_autofree gchar *path = NULL;
		g_autoptr(LatticeExportOptions) options = lattice_export_parse_arguments(arguments, &e->format, &path, &error);

		if (options == NULL)
		{
			lattice_lrg_set_status(self, error->message);
			export_free(e);
			return;
		}
		e->media = lattice_export_options_get_include_media(options);
		e->state = lattice_export_options_get_include_state(options);
		if (lattice_export_options_get_since(options) > 0)
			e->days = (gint)CLAMP((g_get_real_time() / 1000 - lattice_export_options_get_since(options)) / (86400 * 1000), 1, 36500);
		if (path != NULL)
		{
			g_autofree gchar *full = lattice_path_expand(path);

			e->path = g_canonicalize_filename(full, NULL);
			e->path_typed = TRUE;
		}
	}
	title = g_strdup_printf("Export %s", lattice_room_get_display_name(room));
	form = lattice_lrg_open_form(self, &export_funcs, title, e, export_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	suggest_path(form);
	lattice_lrg_form_update(form);
}
