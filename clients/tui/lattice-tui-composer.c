/* lattice-tui-composer.c - the composer line
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A readline-like line editor over UTF-8: the cursor is a byte offset that
 * only ever stops on character boundaries, and moves and deletes by
 * characters, not bytes.  Left/Right, Home/End (Ctrl+A/E), Backspace,
 * Delete, Ctrl+W (word), Ctrl+U (to start), Ctrl+K (to end), Up/Down
 * through the history of sent lines, Alt+Enter for a line break.
 *
 * Above the line: the reply/edit banner (lattice_chat_controller_
 * describe_mode()) and the completion popup (LatticeComposerCompletion:
 * / commands, @ people, : emoji, # rooms; Tab or Enter takes it).  Enter
 * hands the text to LatticeChatController; the line clears only when the
 * controller consumed it.
 */

#include "lattice-tui-private.h"

#include <string.h>

#define HISTORY_MAX     (100)
#define COMPLETION_ROWS (6)

/* ── editing ─────────────────────────────────────────────────────────── */

void
lattice_tui_composer_set_text(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_string_assign(self->line, text != NULL ? text : "");
	self->cursor = self->line->len;
	lattice_tui_composer_update_completion(self);
}

static void
insert_text(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_string_insert(self->line, (gssize)self->cursor, text);
	self->cursor += strlen(text);
}

/* Byte offset of the character before / after the cursor. */
static gsize
prev_char(
	LatticeTuiBackend *self,
	gsize              at
){
	const gchar *p;

	if (at == 0)
		return 0;
	p = g_utf8_find_prev_char(self->line->str, self->line->str + at);
	return (p != NULL) ? (gsize)(p - self->line->str) : 0;
}

static gsize
next_char(
	LatticeTuiBackend *self,
	gsize              at
){
	if (at >= self->line->len)
		return self->line->len;
	return (gsize)(g_utf8_next_char(self->line->str + at) - self->line->str);
}

static void
delete_range(
	LatticeTuiBackend *self,
	gsize              from,
	gsize              to
){
	if (to <= from)
		return;
	g_string_erase(self->line, (gssize)from, (gssize)(to - from));
	self->cursor = from;
}

/* Ctrl+W: back over spaces, then over the word. */
static void
delete_word(
	LatticeTuiBackend *self
){
	gsize at;

	at = self->cursor;
	while (at > 0 && g_unichar_isspace(g_utf8_get_char(self->line->str + prev_char(self, at))))
		at = prev_char(self, at);
	while (at > 0 && !g_unichar_isspace(g_utf8_get_char(self->line->str + prev_char(self, at))))
		at = prev_char(self, at);
	delete_range(self, at, self->cursor);
}

/* Up/Down: walk the sent lines, keeping what was being typed. */
static void
history_step(
	LatticeTuiBackend *self,
	gint               delta
){
	gint n;
	gint pos;

	n = (gint)self->history->len;
	if (n == 0)
		return;
	if (self->history_pos < 0)
	{
		if (delta > 0)
			return;
		g_free(self->history_saved);
		self->history_saved = g_strdup(self->line->str);
		pos = n - 1;
	}
	else
		pos = self->history_pos + delta;
	if (pos >= n)
	{
		self->history_pos = -1;
		lattice_tui_composer_set_text(self, self->history_saved);
		return;
	}
	pos = MAX(0, pos);
	self->history_pos = pos;
	lattice_tui_composer_set_text(self, g_ptr_array_index(self->history, pos));
}

static void
history_add(
	LatticeTuiBackend *self,
	const gchar       *text
){
	if (self->history->len > 0 &&
	    g_strcmp0(g_ptr_array_index(self->history, self->history->len - 1), text) == 0)
		return;
	g_ptr_array_add(self->history, g_strdup(text));
	if (self->history->len > HISTORY_MAX)
		g_ptr_array_remove_index(self->history, 0);
}

/* ── completion ──────────────────────────────────────────────────────── */

static gint
cursor_chars(
	LatticeTuiBackend *self
){
	return (gint)g_utf8_pointer_to_offset(self->line->str, self->line->str + self->cursor);
}

void
lattice_tui_composer_update_completion(
	LatticeTuiBackend *self
){
	g_clear_object(&self->completion_items);
	self->completion_active = 0;
	if (self->controller == NULL || self->line->len == 0)
		return;
	self->completion_items = lattice_composer_completion_complete(self->completion, self->line->str,
	                                                              cursor_chars(self), COMPLETION_ROWS);
	if (g_list_model_get_n_items(self->completion_items) == 0)
		g_clear_object(&self->completion_items);
}

static gboolean
completion_open(
	LatticeTuiBackend *self
){
	return self->completion_items != NULL && g_list_model_get_n_items(self->completion_items) > 0;
}

static void
completion_accept(
	LatticeTuiBackend *self
){
	g_autoptr(LatticeCompletionItem) item = NULL;
	g_autofree gchar *result = NULL;
	gint new_cursor;

	item = g_list_model_get_item(self->completion_items, (guint)self->completion_active);
	if (item == NULL)
		return;
	result = lattice_composer_completion_apply(self->line->str, cursor_chars(self), item, &new_cursor);
	g_clear_object(&self->completion_items);
	if (result == NULL)
		return;
	g_string_assign(self->line, result);
	self->cursor = (gsize)(g_utf8_offset_to_pointer(self->line->str, new_cursor) - self->line->str);
}

/* ── drafts ──────────────────────────────────────────────────────────── */

void
lattice_tui_composer_save_draft(
	LatticeTuiBackend *self
){
	LatticeDraftStore *drafts;
	g_autoptr(GError) error = NULL;

	/* drafts are per room; a thread composer keeps none */
	if (self->room_id == NULL || self->controller == NULL || self->thread_root != NULL)
		return;
	drafts = lattice_app_get_drafts(self->app);
	if (!lattice_draft_store_set(drafts, self->room_id,
	                             lattice_chat_controller_get_editing(self->controller) != NULL ? NULL
	                                                                                           : self->line->str,
	                             &error) ||
	    (lattice_draft_store_get_dirty(drafts) && !lattice_draft_store_save(drafts, &error)))
		lattice_tui_set_status(self, error->message);
}

void
lattice_tui_composer_load_draft(
	LatticeTuiBackend *self
){
	lattice_tui_composer_set_text(self, self->thread_root != NULL ? ""
	                                    : lattice_draft_store_get(lattice_app_get_drafts(self->app), self->room_id));
	g_clear_object(&self->completion_items);
}

/* ── sending ─────────────────────────────────────────────────────────── */

static void
send_line(
	LatticeTuiBackend *self
){
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;

	if (self->controller == NULL || self->line->len == 0)
		return;
	text = g_strdup(self->line->str);
	if (!lattice_chat_controller_send_text(self->controller, text, &feedback, &error))
	{
		/* unverified sessions: ask; the text stays for "send anyway" */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
			lattice_tui_send_confirm_open(self, error->message);
		else
			lattice_tui_set_status(self, error->message);
		return;
	}
	history_add(self, text);
	self->history_pos = -1;
	lattice_tui_composer_set_text(self, "");
	lattice_tui_set_status(self, feedback);
	lattice_tui_timeline_bottom(self);
}

/*
 * lattice_tui_composer_key:
 *
 * One key for the composer (insert mode, or always in the emacs keymap).
 *
 * Returns: %TRUE if the key was used
 */
/*
 * edit_externally:
 *
 * Ctrl+G: curses steps aside (endwin()), the external editor runs in the
 * foreground on this terminal with the draft (lattice_editor_edit_sync(),
 * a private 0600 file that is wiped afterwards), and the screen comes
 * back with the edited text in the composer.
 */
static void
edit_externally(
	LatticeTuiBackend *self
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *draft = g_strndup(self->line->str, self->line->len);

	def_prog_mode();
	endwin();
	text = lattice_editor_edit_sync(lattice_app_get_config(self->app), draft, &error);
	reset_prog_mode();
	clearok(curscr, TRUE);
	refresh();
	if (text == NULL)
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_composer_set_text(self, text);
	lattice_tui_queue_redraw(self);
}

gboolean
lattice_tui_composer_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	/* the completion popup has the keys it needs while open */
	if (completion_open(self))
	{
		guint n = g_list_model_get_n_items(self->completion_items);

		if (function_key && ch == KEY_UP)
		{
			self->completion_active = (self->completion_active + (gint)n - 1) % (gint)n;
			return TRUE;
		}
		if (function_key && ch == KEY_DOWN)
		{
			self->completion_active = (self->completion_active + 1) % (gint)n;
			return TRUE;
		}
		if (!function_key && !alt && (ch == '\t' || ch == '\r' || ch == '\n'))
		{
			completion_accept(self);
			return TRUE;
		}
		if (!function_key && ch == 27)
		{
			g_clear_object(&self->completion_items);
			return TRUE;
		}
	}

	if (function_key)
	{
		switch (ch)
		{
		case KEY_LEFT:
			self->cursor = prev_char(self, self->cursor);
			break;
		case KEY_RIGHT:
			self->cursor = next_char(self, self->cursor);
			break;
		case KEY_HOME:
			self->cursor = 0;
			break;
		case KEY_END:
			self->cursor = self->line->len;
			break;
		case KEY_BACKSPACE:
			delete_range(self, prev_char(self, self->cursor), self->cursor);
			break;
		case KEY_DC:
			delete_range(self, self->cursor, next_char(self, self->cursor));
			break;
		case KEY_UP:
			/* an empty line edits the last own message, like the GTK composer */
			if (self->line->len == 0 && self->history_pos < 0 && self->controller != NULL)
			{
				g_autofree gchar *text = NULL;

				if (lattice_chat_controller_start_edit_last(self->controller, &text))
				{
					lattice_tui_composer_set_text(self, text);
					return TRUE;
				}
			}
			history_step(self, -1);
			return TRUE;
		case KEY_DOWN:
			history_step(self, 1);
			return TRUE;
		case KEY_ENTER:
			send_line(self);
			return TRUE;
		default:
			return FALSE;
		}
		lattice_tui_composer_update_completion(self);
		return TRUE;
	}

	if (alt)
	{
		if (ch == '\r' || ch == '\n')
		{
			insert_text(self, "\n");
			return TRUE;
		}
		return FALSE;
	}

	switch (ch)
	{
	case '\r':
	case '\n':
		send_line(self);
		return TRUE;
	case 127:
	case 8:
		delete_range(self, prev_char(self, self->cursor), self->cursor);
		break;
	case 1:  /* Ctrl+A */
		self->cursor = 0;
		break;
	case 5:  /* Ctrl+E */
		self->cursor = self->line->len;
		break;
	case 2:  /* Ctrl+B */
		self->cursor = prev_char(self, self->cursor);
		break;
	case 6:  /* Ctrl+F */
		self->cursor = next_char(self, self->cursor);
		break;
	case 4:  /* Ctrl+D */
		delete_range(self, self->cursor, next_char(self, self->cursor));
		break;
	case 11: /* Ctrl+K */
		delete_range(self, self->cursor, self->line->len);
		break;
	case 21: /* Ctrl+U */
		delete_range(self, 0, self->cursor);
		break;
	case 23: /* Ctrl+W */
		delete_word(self);
		break;
	case 7:  /* Ctrl+G: the external editor */
		edit_externally(self);
		return TRUE;
	case 16: /* Ctrl+P */
		history_step(self, -1);
		return TRUE;
	case 14: /* Ctrl+N */
		history_step(self, 1);
		return TRUE;
	case '\t':
		return TRUE;
	default:
		if (ch < 32 || ch == 127)
			return FALSE;
		{
			gchar utf8[8];
			gint len = g_unichar_to_utf8((gunichar)ch, utf8);

			utf8[len] = '\0';
			if (!g_unichar_validate((gunichar)ch))
				return TRUE;
			insert_text(self, utf8);
		}
		break;
	}
	self->history_pos = -1;
	lattice_tui_composer_update_completion(self);
	return TRUE;
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* Rows the composer needs: the banner, if any, and the line. */
gint
lattice_tui_composer_height(
	LatticeTuiBackend *self
){
	g_autofree gchar *mode = NULL;

	mode = (self->controller != NULL) ? lattice_chat_controller_describe_mode(self->controller) : NULL;
	return (mode != NULL) ? 2 : 1;
}

/*
 * lattice_tui_composer_draw:
 *
 * The banner and the line at row @y; the line scrolls sideways to keep the
 * cursor in view.  Returns the screen column of the cursor.
 */
gint
lattice_tui_composer_draw(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               width
){
	g_autofree gchar *mode = NULL;
	g_autofree gchar *shown = NULL;
	g_autofree gchar *before = NULL;
	const gchar *prompt;
	gint prompt_w;
	gint avail;
	gint cursor_col;
	gint skip;
	const gchar *p;

	mode = (self->controller != NULL) ? lattice_chat_controller_describe_mode(self->controller) : NULL;
	if (mode != NULL)
	{
		g_autofree gchar *banner = g_strdup_printf(" %s %s  (Esc cancels)",
		                                           lattice_chat_controller_get_editing(self->controller) != NULL
		                                           ? "\xe2\x9c\x8e" : "\xe2\x86\xb3", mode);
		g_autofree gchar *cut = lattice_tui_ellipsize(banner, width);

		lattice_tui_fill(y, x, 1, width, PAIR_VIEW);
		lattice_tui_draw_text(y, x, width, cut, A_BOLD, PAIR_ACCENT);
		y++;
	}

	lattice_tui_fill(y, x, 1, width, PAIR_COMPOSER);
	if (self->controller == NULL)
	{
		lattice_tui_draw_text(y, x + 1, width - 2, "Open a room to write", A_DIM, PAIR_COMPOSER);
		return -1;
	}
	prompt = (self->mode == TUI_MODE_INSERT) ? "\xe2\x9d\xaf " : "  ";
	prompt_w = 2;
	lattice_tui_draw_text(y, x + 1, prompt_w, prompt, A_BOLD, PAIR_ACCENT);
	avail = MAX(4, width - prompt_w - 2);

	if (self->line->len == 0)
	{
		const gchar *hint = (self->mode == TUI_MODE_INSERT) ? "Message (Enter sends, / commands, @ people, : emoji)"
		                                                    : "i to write, ? for help";

		lattice_tui_draw_text(y, x + 1 + prompt_w, avail, hint, A_DIM, PAIR_COMPOSER);
		return x + 1 + prompt_w;
	}

	/* line breaks typed with Alt+Enter show as ⏎ */
	before = g_strndup(self->line->str, self->cursor);
	cursor_col = lattice_tui_text_width(before);
	skip = MAX(0, cursor_col - avail + 1);
	{
		g_autoptr(GString) visible = g_string_new(NULL);
		gint col = 0;

		for (p = self->line->str; *p != '\0'; p = g_utf8_next_char(p))
		{
			gunichar c = g_utf8_get_char(p);
			gint w = (c == '\n') ? 1 : wcwidth((wchar_t)c);

			if (w < 0)
				continue;
			if (col >= skip)
			{
				if (c == '\n')
					g_string_append(visible, "\xe2\x8f\x8e");
				else
					g_string_append_unichar(visible, c);
			}
			col += w;
		}
		shown = g_string_free(g_steal_pointer(&visible), FALSE);
	}
	lattice_tui_draw_text(y, x + 1 + prompt_w, avail, shown, A_NORMAL, PAIR_COMPOSER);
	return x + 1 + prompt_w + cursor_col - skip;
}

/*
 * lattice_tui_completion_draw:
 *
 * The popup above the composer, its bottom row at @bottom.
 */
void
lattice_tui_completion_draw(
	LatticeTuiBackend *self,
	gint               bottom,
	gint               x,
	gint               width
){
	guint n;
	guint i;
	gint w;

	if (!completion_open(self))
		return;
	n = g_list_model_get_n_items(self->completion_items);
	w = MIN(width - 2, 56);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeCompletionItem) item = g_list_model_get_item(self->completion_items, i);
		gint y = bottom - (gint)n + 1 + (gint)i;
		gboolean active = (gint)i == self->completion_active;
		gshort pair = active ? PAIR_POPUP_SEL : PAIR_POPUP;
		const gchar *label = lattice_completion_item_get_label(item);
		const gchar *detail = lattice_completion_item_get_detail(item);
		gint label_w = lattice_tui_text_width(label);

		lattice_tui_fill(y, x, 1, w + 1, pair);
		lattice_tui_draw_text(y, x + 2, w - 2, label, A_BOLD, pair);
		if (detail != NULL && label_w + 4 < w)
		{
			g_autofree gchar *cut = lattice_tui_ellipsize(detail, w - label_w - 5);

			lattice_tui_draw_text(y, x + 4 + label_w, w - label_w - 5, cut, A_NORMAL,
			                      active ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
		}
	}
}
