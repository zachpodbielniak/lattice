/* lattice-tui-keys.c - key sequences, M-x and the minibuffer in the terminal
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library does the work (lattice-keymap.c, lattice-minibuffer.c,
 * lattice-commands.c); this file gives it the terminal's keys and draws
 * it over the bottom rows:
 *
 *   - a key from get_wch() gets its canonical name: control codes are
 *     C-a .. C-z (TAB, RET, ESC and DEL keep their names), the Escape
 *     prefix is M-, function keys are named (Up, Page_Down, F5);
 *   - the open prompt takes every key; otherwise the keymap does, with
 *     "typing" meaning insert mode (or the emacs profile, always);
 *     anything it passes goes on to the vi / emacs keys as before;
 *   - doom and emacs make C-c a prefix (C-c C-c sends, C-c C-k clears),
 *     so Ctrl+C no longer quits there: C-x C-c does.  The vim profile
 *     keeps Ctrl+C;
 *   - the minibuffer covers the bottom rows while it has something:
 *     the matches (at most MB_ROWS, the matched characters bold and
 *     underlined), the status line (prompt and input, the keys so far, a
 *     message) and the hint line (key / what it does).
 */

#include "lattice-tui-private.h"

#include <string.h>

#define MB_ROWS (10)

/* ── key names ───────────────────────────────────────────────────────── */

/* The canonical name of a key from get_wch(), or NULL. */
gchar *
lattice_tui_key_name(
	wint_t   ch,
	gboolean function_key,
	gboolean alt
){
	LatticeKeyModifiers mods = alt ? LATTICE_KEY_ALT : LATTICE_KEY_NONE;
	const gchar *named = NULL;
	gchar fname[8];

	if (function_key)
	{
		switch (ch)
		{
		case KEY_UP:        named = "Up"; break;
		case KEY_DOWN:      named = "Down"; break;
		case KEY_LEFT:      named = "Left"; break;
		case KEY_RIGHT:     named = "Right"; break;
		case KEY_HOME:      named = "Home"; break;
		case KEY_END:       named = "End"; break;
		case KEY_PPAGE:     named = "Page_Up"; break;
		case KEY_NPAGE:     named = "Page_Down"; break;
		case KEY_DC:        named = "Delete"; break;
		case KEY_IC:        named = "Insert"; break;
		case KEY_BACKSPACE: named = "DEL"; break;
		case KEY_ENTER:     named = "RET"; break;
		case KEY_BTAB:      named = "TAB"; mods |= LATTICE_KEY_SHIFT; break;
		default:
			if (ch >= (wint_t)KEY_F(1) && ch <= (wint_t)KEY_F(12))
			{
				g_snprintf(fname, sizeof fname, "F%d", (gint)(ch - KEY_F0));
				named = fname;
			}
			break;
		}
		return named != NULL ? lattice_key_name(0, named, mods) : NULL;
	}
	switch (ch)
	{
	case 0:    return lattice_key_name(0, "SPC", mods | LATTICE_KEY_CTRL);
	case '\t': return lattice_key_name(0, "TAB", mods);
	/* with nonl() Enter is \r; \n is Ctrl+J (down a minibuffer list) */
	case '\r': return lattice_key_name(0, "RET", mods);
	case '\n': return lattice_key_name('j', NULL, mods | LATTICE_KEY_CTRL);
	case 27:   return lattice_key_name(0, "ESC", mods);
	case 127:  return lattice_key_name(0, "DEL", mods);
	default:
		break;
	}
	if (ch >= 1 && ch <= 26)
		return lattice_key_name((gunichar)('a' + ch - 1), NULL, mods | LATTICE_KEY_CTRL);
	if (ch < 32)
		return NULL;
	return lattice_key_name((gunichar)ch, NULL, mods);
}

/* ── running keys ────────────────────────────────────────────────────── */

static void
run_command(
	LatticeTuiBackend *self,
	const gchar       *command
){
	lattice_commands_set_room_id(self->commands, self->room_id);
	lattice_commands_run(self->commands, command);
}

/**
 * lattice_tui_keys_feed_name:
 * @self: the backend
 * @key: a key's canonical name
 *
 * One key through the prompt, then the keymap.
 *
 * Returns: whether the key was taken
 */
gboolean
lattice_tui_keys_feed_name(
	LatticeTuiBackend *self,
	const gchar       *key
){
	g_autofree gchar *command = NULL;
	gboolean typing;

	if (key == NULL || self->minibuffer == NULL || self->keymap == NULL)
		return FALSE;
	if (lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		return lattice_minibuffer_handle_key(self->minibuffer, key);
	typing = !self->vi || self->mode != TUI_MODE_NORMAL;
	/* a count before a key in normal mode: 5k, 3 C-y */
	if (!typing && lattice_keymap_get_pending(self->keymap) == NULL && key[0] >= '0' && key[0] <= '9' &&
	    key[1] == '\0' && (key[0] != '0' || self->key_count > 0))
	{
		g_autofree gchar *shown = NULL;

		self->key_count = MIN(self->key_count * 10 + (guint)(key[0] - '0'), 9999u);
		shown = g_strdup_printf("%u", self->key_count);
		lattice_minibuffer_echo(self->minibuffer, shown, NULL);
		return TRUE;
	}
	switch (lattice_keymap_feed(self->keymap, key, typing, &command))
	{
	case LATTICE_KEY_RESULT_PENDING:
	{
		g_autoptr(GPtrArray) hints = lattice_keymap_get_continuations(self->keymap, typing);

		lattice_minibuffer_echo(self->minibuffer, lattice_keymap_get_pending(self->keymap), hints);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_COMMAND:
	{
		guint count = self->key_count;

		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		/* the motions and the scrolls take the count */
		if (count > 1 && (g_str_has_prefix(command, "select-") || g_str_has_prefix(command, "scroll-")))
		{
			g_autofree gchar *counted = g_strdup_printf("%s %u", command, count);

			run_command(self, counted);
		}
		else
			run_command(self, command);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_QUIT:
		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, "Quit");
		return TRUE;
	case LATTICE_KEY_RESULT_UNDEFINED:
	{
		g_autofree gchar *text = g_strdup_printf("%s is undefined", command);

		self->key_count = 0;
		lattice_minibuffer_echo(self->minibuffer, NULL, NULL);
		lattice_minibuffer_message(self->minibuffer, text);
		return TRUE;
	}
	case LATTICE_KEY_RESULT_PASS:
	default:
		self->key_count = 0;
		return FALSE;
	}
}

/**
 * lattice_tui_keys_handle:
 * @self: the backend
 * @ch: the key from get_wch()
 * @function_key: whether @ch is a KEY_* code
 * @alt: whether Escape came before it (Alt)
 *
 * Returns: whether the key was the keymap's or the prompt's
 */
gboolean
lattice_tui_keys_handle(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	g_autofree gchar *key = lattice_tui_key_name(ch, function_key, alt);

	if (key == NULL)
		return FALSE;
	if (lattice_tui_keys_feed_name(self, key))
	{
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	return FALSE;
}

/* ── the terminal's commands ─────────────────────────────────────────── */

#define BACKEND(commands) ((LatticeTuiBackend *)g_object_get_data(G_OBJECT(commands), "lattice-backend"))

static void
cmd_send(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_tui_composer_send(self);
}

static void
cmd_clear(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self == NULL)
		return;
	lattice_tui_composer_set_text(self, "");
	lattice_minibuffer_message(self->minibuffer, "Cleared");
}

static void
cmd_insert(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->room_id != NULL)
		self->mode = TUI_MODE_INSERT;
}

static void
cmd_scroll(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);
	gint page;

	gint count = argument != NULL ? (gint)CLAMP(g_ascii_strtoll(argument, NULL, 10), 1, 9999) : 1;

	if (self == NULL)
		return;
	page = MAX(1, self->rows - 6);
	switch (GPOINTER_TO_INT(user_data))
	{
	case 1:  lattice_tui_timeline_scroll(self, count * page / 2); break;
	case -1: lattice_tui_timeline_scroll(self, -count * page / 2); break;
	case 2:  lattice_tui_timeline_scroll(self, 1 << 20); break;
	case 3:  lattice_tui_timeline_scroll(self, count); break;
	case -3: lattice_tui_timeline_scroll(self, -count); break;
	default: lattice_tui_timeline_bottom(self); break;
	}
}

static void
cmd_room_step(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	if (self != NULL)
		lattice_tui_rooms_move(self, GPOINTER_TO_INT(user_data));
}

static void
cmd_overlay(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	if (self != NULL)
		lattice_tui_overlay_open(self, (TuiOverlay)GPOINTER_TO_INT(user_data));
}

static void
cmd_search_rooms(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		self->mode = TUI_MODE_FILTER;
}

/* review-identities: who in the room is not verified, or has a new identity */
static void
cmd_identities(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_tui_room_members_open(self);
}

/* held-messages: what an earlier run could not send */
static void
cmd_held(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_tui_held_open(self);
}

static void
cmd_threads(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		lattice_tui_threads_open(self);
}

static void
cmd_editor(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL && self->room_id != NULL)
		lattice_tui_composer_edit_externally(self);
}

/* ai-rephrase: the composer's line, rephrased (the library asks how) */
static void
cmd_ai_rephrase(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)user_data;
	if (argument != NULL && *argument != '\0')
	{
		lattice_commands_ai_rephrase(commands, argument);
		return;
	}
	if (self == NULL || self->room_id == NULL)
		return;
	lattice_commands_set_room_id(commands, self->room_id);
	lattice_commands_ai_rephrase(commands, self->line->str);
}

static void
cmd_quit(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self != NULL)
		self->quit_requested = TRUE;
}

/*
 * copy-selection (M-w): text on a terminal is selected by the terminal,
 * not by lattice, so this says how: lattice has the mouse, so the
 * terminal selects with Shift held and copies with its own keys.
 */
static void
cmd_copy_selection(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self == NULL)
		return;
	lattice_minibuffer_message(self->minibuffer,
	                           "Your terminal copies here: hold Shift, drag to select, then its copy key");
}

static void
cmd_keyboard_quit(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeTuiBackend *self = BACKEND(commands);

	(void)argument;
	(void)user_data;
	if (self == NULL)
		return;
	lattice_keymap_reset(self->keymap);
	if (self->controller != NULL &&
	    (lattice_chat_controller_get_editing(self->controller) != NULL ||
	     lattice_chat_controller_get_reply_to(self->controller) != NULL))
	{
		gboolean editing = lattice_chat_controller_get_editing(self->controller) != NULL;

		/* leave reply or edit (an edit's text goes) */
		lattice_chat_controller_cancel(self->controller);
		if (editing)
			lattice_tui_composer_end_edit(self);
	}
	lattice_minibuffer_message(self->minibuffer, "Quit");
}

static void
on_open_room(
	LatticeCommands *commands,
	const gchar     *room_id,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	lattice_tui_open_room(self, room_id);
	self->mode = TUI_MODE_INSERT;
	lattice_tui_queue_redraw(self);
}

/* A search result chosen: its room, scrolled to it. */
static void
on_open_event(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *event_id,
	gint64           ts_ms,
	gpointer         user_data
){
	(void)commands;
	lattice_tui_query_jump(user_data, room_id, event_id, ts_ms);
}

/* message-actions: Copy text (as ...), Copy link */
static void
on_copy_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	(void)commands;
	if (!lattice_tui_copy_text(user_data, text))
		lattice_tui_set_status(user_data, "too long for the terminal's clipboard");
}

/* message-actions: View source, Share */
static void
on_show_text(
	LatticeCommands *commands,
	const gchar     *title,
	const gchar     *text,
	gpointer         user_data
){
	(void)commands;
	lattice_tui_reader_open(user_data, title, text);
}

/* message-actions: Reply in thread */
static void
on_open_thread(
	LatticeCommands *commands,
	const gchar     *room_id,
	const gchar     *root_id,
	gpointer         user_data
){
	(void)commands;
	lattice_tui_open_thread(user_data, room_id, root_id);
}

static gboolean
on_propose_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_tui_query_propose(user_data, query);
	return TRUE;
}

static void
on_open_query(
	LatticeCommands *commands,
	const gchar     *query,
	gpointer         user_data
){
	(void)commands;
	lattice_tui_query_open(user_data, query);
}

/* A file being sent: kept so that "send anyway" sends the same one. */
typedef struct
{
	LatticeTuiBackend *self;   /* ref */
	gchar             *path;
} AttachJob;

static void attach_send(LatticeTuiBackend *self, LatticeChatController *controller, gpointer data);

static void
on_attach_queued(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AttachJob *job = user_data;
	g_autoptr(LatticeTuiBackend) self = job->self;
	g_autofree gchar *path = job->path;
	g_autoptr(GError) error = NULL;

	g_free(job);
	if (lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error) || self->app == NULL)
		return;
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		lattice_tui_send_confirm_ask(self, LATTICE_CHAT_CONTROLLER(source), error->message, TRUE, attach_send,
		                             g_steal_pointer(&path), g_free);
	else if (self->minibuffer != NULL)
		lattice_minibuffer_message(self->minibuffer, error->message);
	lattice_tui_queue_redraw(self);
}

/* Sends the file at @data (a path) to @controller's room (TuiSendAgain):
 * looked at on a worker thread; a refusal comes back as a message. */
static void
attach_send(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	gpointer               data
){
	AttachJob *job;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;

	job = g_new0(AttachJob, 1);
	job->self = g_object_ref(self);
	job->path = g_strdup(data);
	lattice_chat_controller_send_attachment_async(controller, job->path, NULL, NULL, on_attach_queued, job);
	name = g_path_get_basename(data);
	text = g_strdup_printf("Sending %s", name);
	if (self->minibuffer != NULL)
		lattice_minibuffer_message(self->minibuffer, text);
	lattice_tui_queue_redraw(self);
}

static void
on_attach_file(
	LatticeCommands *commands,
	const gchar     *path,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	/* the terminal has no attachment strip: the file goes at once */
	if (self->controller != NULL)
		attach_send(self, self->controller, (gpointer)path);
}

static void
on_focus_composer(
	LatticeCommands *commands,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	self->mode = TUI_MODE_INSERT;
	lattice_tui_queue_redraw(self);
}

static void
on_composer_text(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeTuiBackend *self = user_data;

	(void)commands;
	/* the text of a message the library began to edit, or a draft */
	if (self->controller != NULL && lattice_chat_controller_get_editing(self->controller) != NULL)
		lattice_tui_composer_begin_edit(self, text);
	else
		lattice_tui_composer_set_text(self, text);
	self->mode = TUI_MODE_INSERT;
	lattice_tui_queue_redraw(self);
}

static void
on_minibuffer_changed(
	LatticeMinibuffer *mb,
	gpointer           user_data
){
	(void)mb;
	lattice_tui_queue_redraw(user_data);
}

static void
register_commands(
	LatticeTuiBackend *self
){
	LatticeCommands *c = self->commands;

	g_object_set_data(G_OBJECT(c), "lattice-backend", self);
	lattice_commands_register(c, "send-message", "Send the line", cmd_send, NULL, NULL);
	lattice_commands_register(c, "copy-selection", "How to copy text in a terminal", cmd_copy_selection, NULL, NULL);
	lattice_commands_register(c, "clear-message", "Clear the line", cmd_clear, NULL, NULL);
	lattice_commands_register(c, "focus-composer", "Write (insert mode)", cmd_insert, NULL, NULL);
	lattice_commands_register(c, "scroll-half-down", "Scroll down half a page", cmd_scroll, GINT_TO_POINTER(-1),
	                          NULL);
	lattice_commands_register(c, "scroll-half-up", "Scroll up half a page", cmd_scroll, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "scroll-line-down", "Scroll down one line (vim C-e)", cmd_scroll, GINT_TO_POINTER(-3),
	                          NULL);
	lattice_commands_register(c, "scroll-line-up", "Scroll up one line (vim C-y)", cmd_scroll, GINT_TO_POINTER(3),
	                          NULL);
	lattice_commands_register(c, "scroll-top", "Scroll to the oldest message loaded", cmd_scroll,
	                          GINT_TO_POINTER(2), NULL);
	lattice_commands_register(c, "scroll-bottom", "Scroll to the newest message", cmd_scroll, GINT_TO_POINTER(0),
	                          NULL);
	lattice_commands_register(c, "next-room", "The next room in the list", cmd_room_step, GINT_TO_POINTER(1), NULL);
	lattice_commands_register(c, "previous-room", "The previous room in the list", cmd_room_step,
	                          GINT_TO_POINTER(-1), NULL);
	lattice_commands_register(c, "search-rooms", "Filter the room list", cmd_search_rooms, NULL, NULL);
	lattice_commands_register(c, "room-settings", "The room's details and members", cmd_overlay,
	                          GINT_TO_POINTER(TUI_OVERLAY_ROOM_INFO), NULL);
	lattice_commands_register(c, "preferences", "Settings (every option)", cmd_overlay,
	                          GINT_TO_POINTER(TUI_OVERLAY_SETTINGS), NULL);
	lattice_commands_register(c, "threads", "The room's threads", cmd_threads, NULL, NULL);
	lattice_commands_register(c, "review-identities", "Who here is not verified, or has a new identity",
	                          cmd_identities, NULL, NULL);
	lattice_commands_register(c, "held-messages", "Messages an earlier run did not send: send or discard them",
	                          cmd_held, NULL, NULL);
	lattice_commands_register(c, "edit-in-editor", "Write the message in $EDITOR (composer.editor)", cmd_editor,
	                          NULL, NULL);
	lattice_commands_register(c, "ai-rephrase", "AI: rephrase the composer's text", cmd_ai_rephrase, NULL, NULL);
	lattice_commands_register(c, "quit", "Quit lattice", cmd_quit, NULL, NULL);
	lattice_commands_register(c, "keyboard-quit", "Cancel: keys, a reply, an edit", cmd_keyboard_quit, NULL, NULL);
	/* the dashboard, widgets and the room info column (lattice-tui-dashboard.c) */
	lattice_tui_dashboard_register(self);
}

/* ── set up ──────────────────────────────────────────────────────────── */

/* The profile: ui.keymap, or (it not in the file, the older one is) the
 * older ui.tui.keymap; else ui.keymap's default (none). */
static LatticeKeymapProfile
choose_profile(
	LatticeTuiBackend *self
){
	LatticeConfig *config = lattice_app_get_config(self->app);
	g_autofree gchar *value = NULL;

	if (lattice_config_is_set(config, "ui.keymap") || !lattice_config_is_set(config, "ui.tui.keymap"))
	{
		value = lattice_config_get_string(config, "ui.keymap");
		return lattice_keymap_profile_from_string(value);
	}
	value = lattice_config_get_string(config, "ui.tui.keymap");
	return g_strcmp0(value, "emacs") == 0 ? LATTICE_KEYMAP_PROFILE_EMACS : LATTICE_KEYMAP_PROFILE_DOOM;
}

/**
 * lattice_tui_keys_init:
 * @self: the backend
 *
 * The keymap (ui.keymap, keys.bindings), the minibuffer, the commands.
 * Sets self->vi: modal for doom and vim (lattice_keymap_is_modal()).
 */
void
lattice_tui_keys_init(
	LatticeTuiBackend *self
){
	g_auto(GStrv) lines = NULL;
	guint i;

	self->keymap = lattice_keymap_new(choose_profile(self));
	self->vi = lattice_keymap_is_modal(self->keymap);
	lattice_tui_cursor_bind_keys(self);
	lines = lattice_config_get_string_list(lattice_app_get_config(self->app), "keys.bindings");
	for (i = 0; lines != NULL && lines[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_keymap_bind_from_string(self->keymap, lines[i], &error))
		{
			g_autofree gchar *text = g_strdup_printf("keys.bindings: %s", error->message);

			lattice_tui_set_status(self, text);
		}
	}
	self->minibuffer = lattice_minibuffer_new();
	self->mb_changed_id = g_signal_connect(self->minibuffer, "changed", G_CALLBACK(on_minibuffer_changed), self);
	self->commands = lattice_commands_new(self->app, self->minibuffer, self->keymap);
	register_commands(self);
	lattice_tui_cursor_register(self);
	g_signal_connect(self->commands, "open-room", G_CALLBACK(on_open_room), self);
	g_signal_connect(self->commands, "attach-file", G_CALLBACK(on_attach_file), self);
	g_signal_connect(self->commands, "focus-composer", G_CALLBACK(on_focus_composer), self);
	g_signal_connect(self->commands, "composer-text", G_CALLBACK(on_composer_text), self);
	g_signal_connect(self->commands, "open-event", G_CALLBACK(on_open_event), self);
	g_signal_connect(self->commands, "open-query", G_CALLBACK(on_open_query), self);
	g_signal_connect(self->commands, "propose-query", G_CALLBACK(on_propose_query), self);
	g_signal_connect(self->commands, "copy-text", G_CALLBACK(on_copy_text), self);
	g_signal_connect(self->commands, "show-text", G_CALLBACK(on_show_text), self);
	g_signal_connect(self->commands, "open-thread", G_CALLBACK(on_open_thread), self);
	lattice_tui_ai_connect(self);
}

/**
 * lattice_tui_keys_free:
 * @self: the backend
 */
void
lattice_tui_keys_free(
	LatticeTuiBackend *self
){
	if (self->commands != NULL)
		g_signal_handlers_disconnect_by_data(self->commands, self);
	g_clear_object(&self->commands);
	if (self->minibuffer != NULL)
	{
		g_clear_signal_handler(&self->mb_changed_id, self->minibuffer);
		lattice_minibuffer_cancel(self->minibuffer);
	}
	g_clear_object(&self->minibuffer);
	g_clear_pointer(&self->mb_rows, g_array_unref);
	g_clear_object(&self->keymap);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

/* @text at (@y, @x), the characters at @positions bold and underlined. */
static void
draw_highlighted(
	gint         y,
	gint         x,
	gint         width,
	const gchar *text,
	GArray      *positions,
	attr_t       attr,
	gshort       pair
){
	const gchar *p;
	guint i = 0;
	guint next = 0;
	gint col = 0;

	for (p = text; *p != '\0' && col < width; p = g_utf8_next_char(p), i++)
	{
		g_autofree gchar *one = g_strndup(p, (gsize)(g_utf8_next_char(p) - p));
		gboolean hit = positions != NULL && next < positions->len && g_array_index(positions, guint, next) == i;
		gint w = lattice_tui_text_width(one);

		if (col + w > width)
			break;
		lattice_tui_draw_text(y, x + col, width - col, one, hit ? (attr | A_BOLD | A_UNDERLINE) : attr, pair);
		if (hit)
			next++;
		col += w;
	}
}

/* The hint line(s), wrapped without splitting a pair; returns the rows. */
static GPtrArray *
hint_lines(
	LatticeTuiBackend *self,
	gint               width
){
	GPtrArray *lines = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	GPtrArray *hints = lattice_minibuffer_get_hints(self->minibuffer);
	TuiLine *line = NULL;
	gint used = 0;
	guint i;

	for (i = 0; hints != NULL && i < hints->len; i++)
	{
		LatticeKeyHint *h = g_ptr_array_index(hints, i);
		const gchar *what = lattice_key_hint_get_description(h) != NULL ? lattice_key_hint_get_description(h) : "";
		gint w = lattice_tui_text_width(lattice_key_hint_get_key(h)) + 1 + lattice_tui_text_width(what) + 3;

		if (line == NULL || used + w > width)
		{
			line = lattice_tui_line_new(1);
			g_ptr_array_add(lines, line);
			used = 1;
		}
		lattice_tui_line_add(line, lattice_key_hint_get_key(h), A_BOLD, PAIR_ACCENT);
		lattice_tui_line_add(line, " ", A_NORMAL, PAIR_VIEW);
		lattice_tui_line_add(line, what, A_NORMAL, lattice_key_hint_get_is_prefix(h) ? PAIR_LINK : PAIR_DIM);
		lattice_tui_line_add(line, "   ", A_NORMAL, PAIR_VIEW);
		used += w;
	}
	return lines;
}

/* Match @index on screen row @row, remembered for a click. */
static void
draw_match(
	LatticeTuiBackend *self,
	gint               row,
	guint              index
){
	LatticeMinibuffer *mb = self->minibuffer;
	const LatticeCandidate *c = lattice_minibuffer_get_match(mb, index);
	const gchar *detail = lattice_candidate_get_detail(c);
	gboolean action = lattice_candidate_get_kind(c) == LATTICE_CANDIDATE_ACTION;
	gboolean selected = (gint)index == lattice_minibuffer_get_selected(mb);
	gshort pair = selected ? PAIR_POPUP_SEL : PAIR_POPUP;
	gint label_w = MIN(32, self->cols / 2);
	gint at = (gint)index;

	if (row < 0)
		return;
	g_array_append_val(self->mb_rows, row);
	g_array_append_val(self->mb_rows, at);
	/* an action is read in full, a message as far as its room and date
	 * leave room; the other matches line up in a column */
	if (action)
		label_w = MIN(lattice_tui_text_width(lattice_candidate_get_label(c)), self->cols - 2);
	else if (lattice_candidate_get_kind(c) == LATTICE_CANDIDATE_MESSAGE)
		label_w = MAX(label_w, self->cols - 4 - (detail != NULL ? lattice_tui_text_width(detail) : 0));
	lattice_tui_fill(row, 0, 1, self->cols, pair);
	draw_highlighted(row, 1, label_w, lattice_candidate_get_label(c),
	                 lattice_minibuffer_get_match_positions(mb, index, FALSE), selected || action ? A_BOLD : A_NORMAL,
	                 pair);
	if (detail != NULL && self->cols - label_w - 4 > 0)
		draw_highlighted(row, label_w + 3, self->cols - label_w - 4, detail,
		                 lattice_minibuffer_get_match_positions(mb, index, TRUE), A_NORMAL,
		                 selected ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
}

/**
 * lattice_tui_minibuffer_click:
 * @self: the backend
 * @y: the screen row clicked
 *
 * A click on a match or an action chooses it, as RET on it does.
 *
 * Returns: whether the row was one
 */
gboolean
lattice_tui_minibuffer_click(
	LatticeTuiBackend *self,
	gint               y
){
	guint i;

	if (self->minibuffer == NULL || self->mb_rows == NULL ||
	    lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT)
		return FALSE;
	for (i = 0; i + 1 < self->mb_rows->len; i += 2)
		if (g_array_index(self->mb_rows, gint, i) == y)
		{
			lattice_minibuffer_choose(self->minibuffer, (guint)g_array_index(self->mb_rows, gint, i + 1));
			return TRUE;
		}
	return FALSE;
}

/**
 * lattice_tui_minibuffer_draw:
 * @self: the backend
 *
 * The minibuffer over the bottom rows, the status line's included, while
 * it has something to show: the matches, the prompt's note and its
 * actions, the status line, the hints.
 */
void
lattice_tui_minibuffer_draw(
	LatticeTuiBackend *self
){
	LatticeMinibuffer *mb = self->minibuffer;
	LatticeMinibufferState state;
	g_autoptr(GPtrArray) hints = NULL;
	g_autoptr(GString) status = g_string_new(NULL);
	g_autoptr(GPtrArray) note = NULL;
	guint n;
	guint actions;
	guint first;
	guint shown;
	gint y;
	guint i;

	if (mb == NULL)
		return;
	state = lattice_minibuffer_get_state(mb);
	if (self->mb_rows == NULL)
		self->mb_rows = g_array_new(FALSE, FALSE, sizeof(gint));
	g_array_set_size(self->mb_rows, 0);
	if (state == LATTICE_MINIBUFFER_HIDDEN)
		return;
	hints = hint_lines(self, self->cols - 1);
	n = state == LATTICE_MINIBUFFER_PROMPT ? lattice_minibuffer_get_n_matches(mb) : 0;
	actions = n > 0 ? lattice_minibuffer_get_n_actions(mb) : 0;
	n -= actions;
	first = lattice_minibuffer_get_first_visible(mb, MB_ROWS);
	shown = MIN(n - MIN(first, n), (guint)MB_ROWS);
	/* bottom up: the hints, the status line, the actions, the note, the
	 * matches */
	y = self->rows - (gint)hints->len;
	for (i = 0; i < hints->len; i++)
	{
		lattice_tui_fill(y + (gint)i, 0, 1, self->cols, PAIR_VIEW);
		lattice_tui_draw_line(g_ptr_array_index(hints, i), y + (gint)i, 0, self->cols);
	}
	y--;
	lattice_tui_fill(y, 0, 1, self->cols, PAIR_STATUS);
	if (state == LATTICE_MINIBUFFER_PROMPT)
	{
		const gchar *input = lattice_minibuffer_get_input(mb);
		const gchar *at = g_utf8_offset_to_pointer(input, lattice_minibuffer_get_cursor(mb));
		g_autofree gchar *before = g_strndup(input, (gsize)(at - input));
		gint px = 1 + lattice_tui_text_width(lattice_minibuffer_get_prompt(mb)) + 1;

		lattice_tui_draw_text(y, 1, self->cols - 1, lattice_minibuffer_get_prompt(mb), A_BOLD, PAIR_STATUS);
		lattice_tui_draw_text(y, px, self->cols - px, input, A_NORMAL, PAIR_STATUS);
		if (lattice_minibuffer_get_message(mb) != NULL)
		{
			g_autofree gchar *m = g_strdup_printf("  [%s]", lattice_minibuffer_get_message(mb));

			lattice_tui_draw_text(y, px + lattice_tui_text_width(input), self->cols - px, m, A_DIM, PAIR_STATUS);
		}
		/* the terminal's cursor sits at the minibuffer's */
		curs_set(1);
		move(y, MIN(self->cols - 1, px + lattice_tui_text_width(before)));
	}
	else if (state == LATTICE_MINIBUFFER_ECHO)
	{
		g_string_printf(status, "%s-", lattice_minibuffer_get_sequence(mb));
		lattice_tui_draw_text(y, 1, self->cols - 1, status->str, A_BOLD, PAIR_STATUS);
	}
	else
		lattice_tui_draw_text(y, 1, self->cols - 1, lattice_minibuffer_get_message(mb), A_NORMAL, PAIR_STATUS);
	/* what the prompt offers to do, always in view */
	y -= (gint)actions;
	for (i = 0; i < actions; i++)
		draw_match(self, y + (gint)i, n + i);
	/* what it says about the matches, in full */
	if (state == LATTICE_MINIBUFFER_PROMPT && lattice_minibuffer_get_note(mb) != NULL && self->cols > 4)
	{
		g_autoptr(GPtrArray) segs = g_ptr_array_new();
		TuiSeg seg = { (gchar *)lattice_minibuffer_get_note(mb), A_NORMAL, PAIR_POPUP };

		/* a copy of the text goes into the lines: the segment is ours */
		g_ptr_array_add(segs, &seg);
		note = g_ptr_array_new_with_free_func(lattice_tui_line_free);
		lattice_tui_wrap(note, segs, self->cols - 2, 0, 0);
		y -= (gint)note->len;
		for (i = 0; i < note->len; i++)
		{
			if (y + (gint)i < 0)
				continue;
			lattice_tui_fill(y + (gint)i, 0, 1, self->cols, PAIR_POPUP);
			lattice_tui_draw_line(g_ptr_array_index(note, i), y + (gint)i, 1, self->cols - 2);
		}
	}
	/* the matches above them */
	for (i = 0; i < shown; i++)
		draw_match(self, y - (gint)shown + (gint)i, first + i);
}
