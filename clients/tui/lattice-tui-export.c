/* lattice-tui-export.c - /export in the terminal: run the library's export, ask about plaintext
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * `/export [org|json|html|text] [PATH] [--media] [--no-state] [--days N]
 * [--since DATE] [--until DATE]` exports the open room.  The arguments
 * are the library's to parse (lattice_export_parse_arguments()); without
 * a path the file goes to the documents directory (else home) under
 * lattice_room_export_suggest_filename().  For an end-to-end encrypted
 * room liblattice refuses with LATTICE_ERROR_NEEDS_CONFIRMATION first;
 * this overlay shows its message and exports only after y.
 */

#include "lattice-tui-private.h"

#include <string.h>

/* Forgets the export in flight (or asked about). */
static void
export_clear(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->export_room, g_free);
	g_clear_pointer(&self->export_path, g_free);
	g_clear_pointer(&self->export_confirm, g_free);
	g_clear_object(&self->export_options);
}

static void export_run(LatticeTuiBackend *self);

static void
on_exported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	guint n = 0;

	self->export_busy = FALSE;
	if (lattice_room_export_finish(LATTICE_ROOM(source), result, &n, &error))
	{
		text = g_strdup_printf("/export: %u events written to %s", n, self->export_path);
		lattice_tui_set_status(self, text);
		export_clear(self);
	}
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		/* ask; y runs it again, confirmed */
		g_free(self->export_confirm);
		self->export_confirm = g_strdup(error->message);
		lattice_tui_overlay_open(self, TUI_OVERLAY_EXPORT_CONFIRM);
	}
	else
	{
		text = g_strdup_printf("/export: %s", error->message);
		lattice_tui_set_status(self, text);
		export_clear(self);
	}
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
export_run(
	LatticeTuiBackend *self
){
	LatticeRoom *room;

	room = (self->app != NULL && self->export_room != NULL) ? lattice_app_get_room(self->app, self->export_room)
	                                                       : NULL;
	if (room == NULL)
	{
		lattice_tui_set_status(self, "/export: the room is gone");
		export_clear(self);
		return;
	}
	self->export_busy = TRUE;
	lattice_tui_set_status(self, "/export: writing\xe2\x80\xa6");
	lattice_room_export_async(room, self->export_format, self->export_path,
	                          LATTICE_EXPORT_OPTIONS(self->export_options), NULL, on_exported, g_object_ref(self));
}

/**
 * lattice_tui_export_command:
 * @self: the backend
 * @argument: what followed `/export`
 *
 * Parses the arguments (the library's grammar) and starts exporting the
 * open room.
 */
void
lattice_tui_export_command(
	LatticeTuiBackend *self,
	const gchar       *argument
){
	g_autoptr(LatticeExportOptions) options = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	LatticeExportFormat format;
	LatticeRoom *room;

	if (self->export_busy)
	{
		lattice_tui_set_status(self, "/export: an export is already running");
		return;
	}
	room = (self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
	if (room == NULL)
	{
		lattice_tui_set_status(self, "/export: open a room first");
		return;
	}
	options = lattice_export_parse_arguments(argument, &format, &path, &error);
	if (options == NULL)
	{
		lattice_tui_set_status(self, error->message);
		return;
	}
	if (path == NULL)
	{
		const gchar *docs = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
		g_autofree gchar *name = lattice_room_export_suggest_filename(room, format);

		path = g_build_filename(docs != NULL ? docs : g_get_home_dir(), name, NULL);
	}
	export_clear(self);
	self->export_room = g_strdup(self->room_id);
	self->export_path = g_steal_pointer(&path);
	self->export_format = format;
	self->export_options = G_OBJECT(g_steal_pointer(&options));
	export_run(self);
}

/**
 * lattice_tui_export_draw:
 * @self: the backend
 *
 * The plaintext question: the library's message, the path, y / Esc.
 */
void
lattice_tui_export_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(GPtrArray) segs = NULL;
	g_autofree gchar *where = NULL;
	TuiSeg *seg;
	gint y;
	gint x;
	gint h;
	gint w;
	guint i;

	w = 72;
	h = 11;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "\xe2\x9a\xa0 Export an encrypted room");
	segs = g_ptr_array_new();
	seg = g_new0(TuiSeg, 1);
	seg->text = g_strdup(self->export_confirm != NULL ? self->export_confirm : "");
	seg->attr = A_NORMAL;
	seg->pair = PAIR_POPUP;
	g_ptr_array_add(segs, seg);
	wrapped = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	lattice_tui_wrap(wrapped, segs, w - 4, 0, 0);
	g_free(seg->text);
	g_free(seg);
	for (i = 0; i < wrapped->len && i < 4; i++)
		lattice_tui_draw_line(g_ptr_array_index(wrapped, i), y + 3 + (gint)i, x + 2, w - 4);
	where = g_strdup_printf("To: %s", self->export_path != NULL ? self->export_path : "");
	lattice_tui_draw_text(y + h - 4, x + 2, w - 4, where, A_NORMAL, PAIR_POPUP_DIM);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "y export the plaintext \xc2\xb7 Esc cancel", A_BOLD, PAIR_WARNING);
}

/**
 * lattice_tui_export_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * y exports (confirmed), anything that cancels drops the export.
 *
 * Returns: %TRUE (the overlay takes every key)
 */
gboolean
lattice_tui_export_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (function_key)
		return TRUE;
	if ((ch == 'y' || ch == 'Y') && self->export_options != NULL)
	{
		lattice_export_options_set_confirmed(LATTICE_EXPORT_OPTIONS(self->export_options), TRUE);
		lattice_tui_overlay_close(self);
		export_run(self);
	}
	else if (ch == 27 || ch == 'n' || ch == 'N' || ch == 'q')
	{
		lattice_tui_overlay_close(self);
		lattice_tui_set_status(self, "/export: cancelled");
		export_clear(self);
	}
	return TRUE;
}

/**
 * lattice_tui_export_stop:
 * @self: the backend
 *
 * At the end of run(): forgets a pending export.
 */
void
lattice_tui_export_stop(
	LatticeTuiBackend *self
){
	export_clear(self);
}
