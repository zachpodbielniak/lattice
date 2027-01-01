/* lattice-tui-reader.c - a text to read (message source, share), and the clipboard
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two things the shared commands (lattice-commands.c) ask a frontend for:
 *
 *   ::show-text   an overlay with a title and the text, wrapped to the
 *                 box (a line of a QR code is never wider than a
 *                 terminal that can show it: shorter ones are not
 *                 wrapped).  j/k, Up/Down, PgUp/PgDn and g/G scroll,
 *                 y copies the whole text, Esc or q closes;
 *   ::copy-text   the clipboard, through the terminal: OSC 52, the
 *                 escape sequence terminals (foot, kitty, WezTerm,
 *                 xterm with allowWindowOps, gst) and tmux take for
 *                 it.  Inside tmux it is sent twice: as is (taken with
 *                 set-clipboard on) and wrapped for passthrough (taken
 *                 with allow-passthrough on).  The text is base64: no
 *                 byte of it reaches the terminal as a control
 *                 character.
 *
 * /read is the third: the newest text file somebody sent, which the
 * library makes safe (lattice_file_preview_render_async()).
 *
 * Every string goes through lattice_tui_draw_text(), which drops
 * control characters.
 */

#include "lattice-tui-private.h"

#include <string.h>
#include <unistd.h>

/* the most OSC 52 sends: terminals refuse (or choke on) more */
#define CLIPBOARD_MAX (256 * 1024)

/*
 * lattice_tui_copy_text:
 *
 * Puts @text on the clipboard (OSC 52; see the top of this file).
 * Returns FALSE when it is too long to send.
 */
gboolean
lattice_tui_copy_text(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_autofree gchar *b64 = NULL;
	gsize len;

	(void)self;
	if (text == NULL)
		return FALSE;
	len = strlen(text);
	if (len > CLIPBOARD_MAX)
		return FALSE;
	b64 = g_base64_encode((const guchar *)text, len);
	if (!isatty(STDOUT_FILENO))
		return TRUE;
	fprintf(stdout, "\033]52;c;%s\a", b64);
	if (g_getenv("TMUX") != NULL)
		fprintf(stdout, "\033Ptmux;\033\033]52;c;%s\a\033\\", b64);
	fflush(stdout);
	return TRUE;
}

/*
 * lattice_tui_reader_open:
 *
 * Shows @text under @title until it is closed.
 */
void
lattice_tui_reader_open(
	LatticeTuiBackend *self,
	const gchar       *title,
	const gchar       *text
){
	g_free(self->reader_title);
	g_free(self->reader_text);
	self->reader_title = g_strdup(title != NULL ? title : "");
	self->reader_text = g_strdup(text != NULL ? text : "");
	lattice_tui_overlay_open(self, TUI_OVERLAY_TEXT);
}

/* ── /read: a text file somebody sent ────────────────────────────────── */

typedef struct
{
	LatticeTuiBackend   *self;
	LatticeTimelineItem *item;
	GListModel          *timeline;  /* the room it was asked for in */
} ReadJob;

static void
read_job_free(
	ReadJob *job
){
	g_object_unref(job->self);
	g_object_unref(job->item);
	g_object_unref(job->timeline);
	g_free(job);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ReadJob, read_job_free)

/* Whether the file is still wanted: same room, nothing over it, unlocked. */
static gboolean
read_wanted(
	ReadJob *job
){
	return job->self->timeline != NULL && G_LIST_MODEL(job->self->timeline) == job->timeline &&
	       job->self->overlay == TUI_OVERLAY_NONE &&
	       !lattice_app_lock_get_locked(lattice_app_get_app_lock(job->self->app));
}

static void
on_read_rendered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(ReadJob) job = user_data;
	g_autoptr(LatticeRichText) rich = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	const gchar *name = lattice_timeline_item_get_media_filename(job->item);

	(void)source;
	rich = lattice_file_preview_render_finish(result, NULL, &error);
	if (!read_wanted(job))
		return;
	if (rich == NULL)
	{
		lattice_tui_set_status(job->self, error->message);
		return;
	}
	lattice_tui_set_status(job->self, "");
	text = g_strconcat(lattice_rich_text_get_text(rich),
	                   lattice_rich_text_get_truncated(rich) ? "\n\n(There is more in the file than is shown here.)" : "",
	                   NULL);
	lattice_tui_reader_open(job->self, name != NULL ? name : "File", text);
}

static void
on_read_bytes(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(ReadJob) job = user_data;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item = job->item;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	if (!read_wanted(job))
		return;
	if (bytes == NULL)
	{
		lattice_tui_set_status(job->self, error->message);
		return;
	}
	lattice_file_preview_render_async(bytes, lattice_timeline_item_get_media_filename(item),
	                                  lattice_timeline_item_get_media_mimetype(item), NULL, on_read_rendered,
	                                  g_steal_pointer(&job));
}

/*
 * lattice_tui_reader_read_file:
 *
 * /read: downloads the newest text file of the open room and shows what
 * it says.
 */
void
lattice_tui_reader_read_file(
	LatticeTuiBackend *self
){
	g_autoptr(LatticeTimelineItem) item = NULL;
	ReadJob *job;

	if (self->timeline != NULL)
		item = lattice_file_preview_find_newest(G_LIST_MODEL(self->timeline));
	if (item == NULL)
	{
		lattice_tui_set_status(self, "No text file to read here");
		return;
	}
	job = g_new0(ReadJob, 1);
	job->self = g_object_ref(self);
	job->item = g_object_ref(item);
	job->timeline = g_object_ref(G_LIST_MODEL(self->timeline));
	lattice_tui_set_status(self, "Loading the file\xe2\x80\xa6");
	lattice_app_download_media_async(self->app, lattice_timeline_item_get_media_mxc(item), 0, 0, NULL, on_read_bytes,
	                                 job);
}

/* @text cut into rows at most @width columns wide */
GPtrArray *
lattice_tui_wrap_rows(
	const gchar *text,
	gint         width
){
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_free);
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		GString *row = g_string_new(NULL);
		gint cols = 0;
		const gchar *p;

		if (lines[i + 1] == NULL && lines[i][0] == '\0' && i > 0)
		{
			g_string_free(row, TRUE);
			break;
		}
		for (p = lines[i]; *p != '\0'; p = g_utf8_next_char(p))
		{
			gchar one[8] = { 0 };
			gint w;

			memcpy(one, p, (gsize)(g_utf8_next_char(p) - p));
			w = lattice_tui_text_width(one);
			if (cols + w > width && cols > 0)
			{
				g_ptr_array_add(rows, g_string_free(row, FALSE));
				row = g_string_new(NULL);
				cols = 0;
			}
			g_string_append(row, one);
			cols += w;
		}
		g_ptr_array_add(rows, g_string_free(row, FALSE));
	}
	return rows;
}

void
lattice_tui_reader_draw(
	LatticeTuiBackend *self
){
	g_autoptr(GPtrArray) rows = NULL;
	gint y;
	gint x;
	gint h;
	gint w;
	gint shown;
	gint i;

	w = MIN(self->cols - 2, 100);
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, self->reader_title != NULL ? self->reader_title : "");
	rows = lattice_tui_wrap_rows(self->reader_text != NULL ? self->reader_text : "", w - 4);
	shown = MAX(h - 5, 1);
	self->ov_top = CLAMP(self->ov_top, 0, MAX((gint)rows->len - shown, 0));
	for (i = 0; i < shown && self->ov_top + i < (gint)rows->len; i++)
		lattice_tui_draw_text(y + 2 + i, x + 2, w - 4, g_ptr_array_index(rows, (guint)(self->ov_top + i)), A_NORMAL,
		                      PAIR_POPUP);
	if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_BOLD, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      (gint)rows->len > shown ? "j/k scroll \xc2\xb7 y copy \xc2\xb7 Esc close"
	                                              : "y copy \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

gboolean
lattice_tui_reader_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	gint page = MAX(self->rows - 8, 1);

	if (!function_key && (ch == 27 || ch == 'q'))
	{
		lattice_tui_overlay_close(self);
		g_clear_pointer(&self->reader_title, g_free);
		g_clear_pointer(&self->reader_text, g_free);
		return TRUE;
	}
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_top++;
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_top = MAX(self->ov_top - 1, 0);
	else if ((function_key && ch == KEY_NPAGE) || (!function_key && ch == ' '))
		self->ov_top += page;
	else if (function_key && ch == KEY_PPAGE)
		self->ov_top = MAX(self->ov_top - page, 0);
	else if (!function_key && ch == 'g')
		self->ov_top = 0;
	else if (!function_key && ch == 'G')
		self->ov_top = G_MAXINT / 2;
	else if (!function_key && ch == 'y')
	{
		g_free(self->ov_status);
		self->ov_status = g_strdup(lattice_tui_copy_text(self, self->reader_text) ? "Copied" : "Too long to copy");
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}
