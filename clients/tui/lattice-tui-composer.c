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

/**
 * lattice_tui_composer_paste:
 * @self: the backend
 * @text: pasted text (lattice_tui_paste_add() cleaned it)
 *
 * Puts @text at the cursor as text: its line breaks stay line breaks, and
 * nothing in it is a key, so a paste never sends, never runs a command
 * and never takes a completion.  The popup stays closed until the next
 * key, so Enter after a paste sends what is written.
 */
void
lattice_tui_composer_paste(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_autofree gchar *clean = g_strdup(text);
	gsize len = strlen(clean);

	/* a line copied with its end is that line */
	while (len > 0 && clean[len - 1] == '\n')
		clean[--len] = '\0';
	if (len == 0)
		return;
	g_clear_pointer(&self->spell_suggest, g_strfreev);
	insert_text(self, clean);
	self->history_pos = -1;
	g_clear_object(&self->completion_items);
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
	self->completion_items = lattice_chat_controller_complete(self->controller, self->completion, self->line->str,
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

/* ── editing a message ───────────────────────────────────────────────── */

/* A room's controller outlives the view of the room, and so does the edit
 * it is in.  Beside it, on the controller: what was in the composer before
 * the edit, and the edit's own text while another room is open. */
#define BEFORE_EDIT "lattice-tui-before-edit"
#define EDIT_TEXT   "lattice-tui-edit-text"

/**
 * lattice_tui_composer_begin_edit:
 * @self: the backend
 * @text: (nullable): the message's text
 *
 * The controller began an edit: @text goes into the composer, what was
 * there comes back after it (lattice_tui_composer_end_edit()).
 */
void
lattice_tui_composer_begin_edit(
	LatticeTuiBackend *self,
	const gchar       *text
){
	GObject *controller = G_OBJECT(self->controller);

	/* one edit after another: the first one's is the user's own text */
	if (g_object_get_data(controller, BEFORE_EDIT) == NULL)
		g_object_set_data_full(controller, BEFORE_EDIT, g_strdup(self->line->str), g_free);
	g_object_set_data(controller, EDIT_TEXT, NULL);
	lattice_tui_composer_set_text(self, text);
}

/**
 * lattice_tui_composer_end_edit:
 * @self: the backend
 *
 * The edit was sent or cancelled: the composer has again what it held
 * before it.
 */
void
lattice_tui_composer_end_edit(
	LatticeTuiBackend *self
){
	g_autofree gchar *before = NULL;

	before = g_object_steal_data(G_OBJECT(self->controller), BEFORE_EDIT);
	g_object_set_data(G_OBJECT(self->controller), EDIT_TEXT, NULL);
	lattice_tui_composer_set_text(self, before);
}

/* ── drafts ──────────────────────────────────────────────────────────── */

void
lattice_tui_composer_save_draft(
	LatticeTuiBackend *self
){
	LatticeDraftStore *drafts;
	const gchar *text;
	g_autoptr(GError) error = NULL;

	if (self->room_id == NULL || self->controller == NULL)
		return;
	text = self->line->str;
	/* an edit is no draft: its text waits on the controller, and what was
	 * written before it is the room's draft */
	if (lattice_chat_controller_get_editing(self->controller) != NULL)
	{
		g_object_set_data_full(G_OBJECT(self->controller), EDIT_TEXT, g_strdup(text), g_free);
		text = g_object_get_data(G_OBJECT(self->controller), BEFORE_EDIT);
	}
	/* drafts are per room; a thread composer keeps none */
	if (self->thread_root != NULL)
		return;
	drafts = lattice_app_get_drafts(self->app);
	/* kept in memory now, written on the I/O thread */
	if (!lattice_chat_controller_keep_draft(self->controller, drafts, text, &error))
		lattice_tui_set_status(self, error->message);
	lattice_draft_store_save_in_background(drafts);
}

/* the drafts file came in: an untouched composer shows the room's draft */
static void
on_drafts_loaded(
	GObject    *drafts,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self = user_data;

	(void)pspec;
	g_signal_handler_disconnect(drafts, self->drafts_loaded_id);
	self->drafts_loaded_id = 0;
	if (self->thread_root != NULL || self->room_id == NULL || self->line->len != 0 || self->controller == NULL ||
	    lattice_chat_controller_get_editing(self->controller) != NULL)
		return;
	lattice_tui_composer_set_text(self, lattice_chat_controller_get_draft(self->controller, LATTICE_DRAFT_STORE(drafts)));
	lattice_tui_queue_redraw(self);
}

void
lattice_tui_composer_load_draft(
	LatticeTuiBackend *self
){
	LatticeDraftStore *drafts = lattice_app_get_drafts(self->app);
	const gchar *draft = self->thread_root != NULL ? "" : lattice_chat_controller_get_draft(self->controller, drafts);
	GObject *controller = G_OBJECT(self->controller);

	/* an edit was left by going to another room: it is still an edit, with
	 * the text it had.  Without the text it is dropped: an edit in an empty
	 * composer would replace the message with whatever is typed next */
	if (lattice_chat_controller_get_editing(self->controller) != NULL && g_object_get_data(controller, EDIT_TEXT) != NULL)
	{
		if (self->thread_root == NULL)
			g_object_set_data_full(controller, BEFORE_EDIT, g_strdup(draft != NULL ? draft : ""), g_free);
		draft = g_object_get_data(controller, EDIT_TEXT);
	}
	else
	{
		if (lattice_chat_controller_get_editing(self->controller) != NULL)
			lattice_chat_controller_cancel(self->controller);
		g_object_set_data(controller, BEFORE_EDIT, NULL);
	}
	lattice_tui_composer_set_text(self, draft);
	g_object_set_data(controller, EDIT_TEXT, NULL);
	g_clear_object(&self->completion_items);
	/* still being read off the UI thread: the draft comes in when it is */
	if (!lattice_draft_store_get_loaded(drafts) && self->drafts_loaded_id == 0)
		self->drafts_loaded_id = g_signal_connect(drafts, "notify::loaded", G_CALLBACK(on_drafts_loaded), self);
}

/* ── sending ─────────────────────────────────────────────────────────── */

/* An account command finished: open its room once it is listed. */
static void
on_account_command(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	gchar *room_id;

	room_id = lattice_app_run_account_command_finish(LATTICE_APP(source), result, &error);
	if (room_id == NULL)
	{
		lattice_tui_set_status(self, error->message);
		return;
	}
	g_free(self->pending_room);
	self->pending_room = room_id;
	lattice_tui_set_status(self, "Opening the room\xe2\x80\xa6");
}

/*
 * send_line_no_room:
 *
 * No room is open (a fresh account has none): /join, /dm and /createroom
 * still work, through the library's account commands; anything else
 * says how to start.
 */
static void
send_line_no_room(
	LatticeTuiBackend *self
){
	g_autofree gchar *text = NULL;

	text = g_strdup(self->line->str);
	if (!lattice_app_is_account_command(text))
	{
		lattice_tui_set_status(self, "No room open: /join #room:server, /dm @user:server or /createroom name");
		return;
	}
	history_add(self, text);
	self->history_pos = -1;
	lattice_tui_composer_set_text(self, "");
	lattice_tui_set_status(self, "Working on it\xe2\x80\xa6");
	lattice_app_run_account_command_async(self->app, text, NULL, on_account_command, g_object_ref(self));
}

static void send_line(LatticeTuiBackend *self);

/* "Send anyway" (TuiSendAgain): the very text the question was about, in
 * the room it was refused in; anything else is not sent. */
static void
send_text_again(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	if (self->controller != controller || g_strcmp0(self->line->str, data) != 0)
	{
		lattice_tui_set_status(self, "The message is another one now: nothing was sent");
		return;
	}
	send_line(self);
}

/*
 * send_line:
 *
 * Enter.  The line is taken out of the composer before the controller
 * gets it: a command may open another room or a thread right away, and
 * the line would become this room's draft there.  It comes back when it
 * was refused.
 */
static void
send_line(
	LatticeTuiBackend *self
){
	g_autoptr(LatticeChatController) controller = NULL;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	gboolean editing;
	gsize cursor;

	if (self->line->len == 0)
		return;
	if (self->controller == NULL)
	{
		send_line_no_room(self);
		return;
	}
	controller = g_object_ref(self->controller);
	editing = lattice_chat_controller_get_editing(controller) != NULL;
	text = g_strdup(self->line->str);
	cursor = self->cursor;
	lattice_tui_composer_set_text(self, "");
	lattice_tui_set_status(self, NULL);
	if (!lattice_chat_controller_send_text(controller, text, &feedback, &error))
	{
		if (self->controller == controller && self->line->len == 0)
		{
			lattice_tui_composer_set_text(self, text);
			self->cursor = cursor;
			g_clear_object(&self->completion_items);
		}
		/* unverified sessions: ask; the text stays for "send anyway" */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && self->controller == controller)
			lattice_tui_send_confirm_ask(self, controller, error->message, FALSE, send_text_again, g_strdup(text),
			                             g_free);
		else
			lattice_tui_set_status(self, error->message);
		return;
	}
	history_add(self, text);
	self->history_pos = -1;
	/* an edit went out: what was being written before it comes back */
	if (editing && self->controller == controller && lattice_chat_controller_get_editing(controller) == NULL &&
	    self->line->len == 0)
		lattice_tui_composer_end_edit(self);
	/* without one, a command (/thread) may have said something itself */
	if (feedback != NULL)
		lattice_tui_set_status(self, feedback);
	lattice_tui_timeline_bottom(self);
}

/**
 * lattice_tui_composer_send:
 * @self: the backend
 *
 * Sends the line (send-message: C-c C-c).
 */
void
lattice_tui_composer_send(
	LatticeTuiBackend *self
){
	send_line(self);
}

/*
 * lattice_tui_composer_key:
 *
 * One key for the composer (insert mode, or always in the emacs keymap).
 *
 * Returns: %TRUE if the key was used
 */
/* the editor exited: the terminal comes back, with the edited text */
static void
on_edited(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	(void)source;
	text = lattice_editor_edit_finish(result, &error);
	lattice_tui_reclaim_terminal(self);
	if (text == NULL)
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_composer_set_text(self, text);
	lattice_tui_queue_redraw(self);
}

/*
 * edit_externally:
 *
 * Ctrl+G: curses steps aside (lattice_tui_lend_terminal()), the external
 * editor runs on this terminal with the draft (a private 0600 file made,
 * read back and wiped off the UI thread), and the screen comes back with
 * the edited text in the composer.  The main loop keeps running (sync,
 * timers) while the editor is open; only keys and drawing wait.
 */
static void
edit_externally(
	LatticeTuiBackend *self
){
	g_autofree gchar *draft = g_strndup(self->line->str, self->line->len);

	if (self->terminal_lent)
		return;
	lattice_tui_lend_terminal(self);
	lattice_editor_edit_in_terminal_async(lattice_app_get_config(self->app), draft, NULL, on_edited,
	                                      g_object_ref(self));
}

/**
 * lattice_tui_composer_edit_externally:
 * @self: the backend
 *
 * The draft in the external editor (edit-in-editor: C-c ' in doom and
 * emacs, Ctrl+G in vim).
 */
void
lattice_tui_composer_edit_externally(
	LatticeTuiBackend *self
){
	edit_externally(self);
}

/* ── spell checking (composer.spellcheck) ──────────────────────────────── */

static void
on_spell_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) self = user_data;

	(void)source;
	self->spell_loading = FALSE;
	self->spell = lattice_spell_checker_new_finish(result, NULL);
	lattice_tui_queue_redraw(self);
}

/*
 * spell_checker:
 *
 * The library's checker (enchant, the locale's language), made on a
 * worker thread at first use; NULL when composer.spellcheck is off,
 * nothing can check, or it is still being made.
 */
static LatticeSpellChecker *
spell_checker(
	LatticeTuiBackend *self
){
	if (!lattice_config_get_boolean(lattice_app_get_config(self->app), "composer.spellcheck"))
		return NULL;
	if (self->spell == NULL && !self->spell_tried)
	{
		self->spell_tried = TRUE;
		self->spell_loading = TRUE;
		lattice_spell_checker_new_async(NULL, NULL, on_spell_ready, g_object_ref(self));
	}
	return self->spell;
}

/* Alt+$: suggestions for the misspelled word at (or before) the cursor. */
static void
spell_offer(
	LatticeTuiBackend *self
){
	LatticeSpellChecker *checker = spell_checker(self);
	GString *line;
	g_autofree gchar *message = NULL;
	g_autofree gchar *word = NULL;
	gsize from = 0;
	gsize start;
	gsize end;
	gboolean found = FALSE;
	guint i;

	if (checker == NULL)
	{
		lattice_tui_set_status(self, self->spell_loading ? "The dictionary is still loading"
		                                                 : "Spell checking is off or not available");
		return;
	}
	/* the last misspelled word that starts at or before the cursor */
	while (lattice_spell_checker_next_misspelled(checker, self->line->str, from, &start, &end) &&
	       start <= self->cursor)
	{
		self->spell_start = start;
		self->spell_end = end;
		found = TRUE;
		from = end;
	}
	if (!found)
	{
		lattice_tui_set_status(self, "No misspelled word here");
		return;
	}
	word = g_strndup(self->line->str + self->spell_start, self->spell_end - self->spell_start);
	g_strfreev(self->spell_suggest);
	self->spell_suggest = lattice_spell_checker_suggest(checker, word);
	line = g_string_new(NULL);
	g_string_append_printf(line, "%s:", word);
	for (i = 0; self->spell_suggest != NULL && self->spell_suggest[i] != NULL; i++)
		g_string_append_printf(line, " %u %s", i + 1, self->spell_suggest[i]);
	g_string_append(line, " \xc2\xb7 i ignore \xc2\xb7 Esc");
	message = g_string_free(line, FALSE);
	lattice_tui_set_status(self, message);
}

/* The key after Alt+$: a digit replaces, i ignores, anything else closes. */
static void
spell_choose(
	LatticeTuiBackend *self,
	wint_t             ch
){
	guint n = (self->spell_suggest != NULL) ? g_strv_length(self->spell_suggest) : 0;

	if (ch >= '1' && ch <= '9' && (guint)(ch - '1') < n && self->spell_end <= self->line->len)
	{
		const gchar *with = self->spell_suggest[ch - '1'];

		g_string_erase(self->line, (gssize)self->spell_start, (gssize)(self->spell_end - self->spell_start));
		g_string_insert(self->line, (gssize)self->spell_start, with);
		self->cursor = self->spell_start + strlen(with);
	}
	else if (ch == 'i' && self->spell != NULL && self->spell_end <= self->line->len)
	{
		g_autofree gchar *word = g_strndup(self->line->str + self->spell_start, self->spell_end - self->spell_start);

		lattice_spell_checker_ignore_word(self->spell, word);
	}
	g_clear_pointer(&self->spell_suggest, g_strfreev);
}

/* Screen columns of @c as the composer draws it: a line break and a tab
 * have a mark of their own, one column wide. */
static gint
drawn_width(
	gunichar c
){
	return (c == '\n' || c == '\t') ? 1 : wcwidth((wchar_t)c);
}

/* Screen columns of line[from, to) as the composer draws it. */
static gint
line_cols(
	const gchar *from,
	const gchar *to
){
	const gchar *p;
	gint cols = 0;

	for (p = from; p < to && *p != '\0'; p = g_utf8_next_char(p))
	{
		gint w = drawn_width(g_utf8_get_char(p));

		if (w > 0)
			cols += w;
	}
	return cols;
}

/* Underlines the misspelled words on the composer line. */
static void
spell_underline(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               avail,
	gint               skip
){
	LatticeSpellChecker *checker = spell_checker(self);
	const gchar *text = self->line->str;
	gsize from = 0;
	gsize start;
	gsize end;

	if (checker == NULL)
		return;
	while (lattice_spell_checker_next_misspelled(checker, text, from, &start, &end))
	{
		gint col = line_cols(text, text + start) - skip;
		g_autofree gchar *word = g_strndup(text + start, end - start);

		from = end;
		/* the word under the cursor is still being typed */
		if (self->cursor >= start && self->cursor <= end)
			continue;
		if (col < 0 || col >= avail)
			continue;
		lattice_tui_draw_text(y, x + col, avail - col, word, A_UNDERLINE, PAIR_ERROR);
	}
}

/* Mentions on the composer line drawn as pills, as they will be sent, and
 * the custom emoji that will be sent as pictures in bold accent colour. */
static void
draw_pills(
	LatticeTuiBackend *self,
	gint               y,
	gint               x,
	gint               avail,
	gint               skip
){
	const gchar *text = self->line->str;
	GListModel *packs = self->controller != NULL ? lattice_chat_controller_get_custom_emoji(self->controller) : NULL;
	gsize from = 0;
	gsize start;
	gsize end;

	while (lattice_markdown_next_mention(text, from, &start, &end))
	{
		gint col = line_cols(text, text + start) - skip;
		g_autofree gchar *id = g_strndup(text + start, end - start);

		from = end;
		if (col < 0 || col >= avail)
			continue;
		lattice_tui_draw_text(y, x + col, avail - col, id, A_BOLD, PAIR_MENTION);
	}
	from = 0;
	while (packs != NULL)
	{
		g_autoptr(LatticeSticker) emoji = lattice_sticker_packs_next_emoticon(packs, text, from, &start, &end);
		g_autofree gchar *code = NULL;
		gint col;

		if (emoji == NULL)
			break;
		from = end;
		col = line_cols(text, text + start) - skip;
		if (col < 0 || col >= avail)
			continue;
		code = g_strndup(text + start, end - start);
		lattice_tui_draw_text(y, x + col, avail - col, code, A_BOLD, PAIR_ACCENT);
	}
}

gboolean
lattice_tui_composer_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	/* the key after Alt+$ picks a suggestion */
	if (self->spell_suggest != NULL)
	{
		spell_choose(self, function_key ? 0 : ch);
		return TRUE;
	}
	if (alt && !function_key && ch == '$')
	{
		spell_offer(self);
		return TRUE;
	}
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
					lattice_tui_composer_begin_edit(self, text);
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
		/* an empty line: Enter plays (or stops) the newest voice message */
		if (self->line->len == 0 && lattice_tui_voice_play_newest(self))
			return TRUE;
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
	/* no room: commands only (i to type /join, /dm, /createroom) */
	if (self->controller == NULL && self->mode != TUI_MODE_INSERT)
	{
		lattice_tui_draw_text(y, x + 1, width - 2,
		                      lattice_app_get_active_account(self->app) != NULL
		                      ? "Open a room, or press i: /join #room:server, /dm @user:server, /createroom name"
		                      : "Open a room to write", A_DIM, PAIR_COMPOSER);
		return -1;
	}
	prompt = (self->mode == TUI_MODE_INSERT) ? "\xe2\x9d\xaf " : "  ";
	prompt_w = 2;
	lattice_tui_draw_text(y, x + 1, prompt_w, prompt, A_BOLD, PAIR_ACCENT);
	avail = MAX(4, width - prompt_w - 2);

	if (self->line->len == 0)
	{
		const gchar *hint = (self->controller == NULL) ? "/join #room:server, /dm @user:server or /createroom name"
		                    : (self->mode == TUI_MODE_INSERT) ? "Message (Enter sends, / commands, @ people, : emoji)"
		                                                      : "i to write, ? for help";

		lattice_tui_draw_text(y, x + 1 + prompt_w, avail, hint, A_DIM, PAIR_COMPOSER);
		return x + 1 + prompt_w;
	}

	/* line breaks (Alt+Enter, a paste) show as ⏎, tabs as ⇥ */
	cursor_col = line_cols(self->line->str, self->line->str + self->cursor);
	skip = MAX(0, cursor_col - avail + 1);
	{
		g_autoptr(GString) visible = g_string_new(NULL);
		gint col = 0;

		for (p = self->line->str; *p != '\0'; p = g_utf8_next_char(p))
		{
			gunichar c = g_utf8_get_char(p);
			gint w = drawn_width(c);

			if (w < 0)
				continue;
			if (col >= skip)
			{
				if (c == '\n')
					g_string_append(visible, "\xe2\x8f\x8e");
				else if (c == '\t')
					g_string_append(visible, "\xe2\x87\xa5");
				else
					g_string_append_unichar(visible, c);
			}
			col += w;
		}
		shown = g_string_free(g_steal_pointer(&visible), FALSE);
	}
	lattice_tui_draw_text(y, x + 1 + prompt_w, avail, shown, A_NORMAL, PAIR_COMPOSER);
	draw_pills(self, y, x + 1 + prompt_w, avail, skip);
	spell_underline(self, y, x + 1 + prompt_w, avail, skip);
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
