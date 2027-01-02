/* lattice-commands.c - named commands: M-x, find-file, switch-room, save
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every key binding (lattice-keymap.c) names a command; this is where
 * names become actions.  The library registers the commands it can carry
 * out by itself through the minibuffer (lattice-minibuffer.c):
 *
 *   execute-command    M-x: every command, with its keys; runs the one chosen
 *   find-file          C-x C-f: file names, from "~/"; the file chosen is
 *                      attached to the room (rooms are switch-room's: C-x b)
 *   attach-file        C-c C-a: the same
 *   switch-room        C-x b: the rooms, most recent first
 *   save               C-x C-s: what to save: the chat history (then the
 *                      format and the file; an encrypted room asks first,
 *                      the export being plaintext) or an attachment (the
 *                      room's newest first, then where)
 *   describe-bindings  C-h b: every key in force; runs the one chosen
 *   next-theme         the next theme (saved, comments kept)
 *   mark-all-read      every room read
 *   add-emoji          a custom emoji from a picture: the file, its name
 *   remove-emoji       take a custom emoji out of your pack or the room's
 *   share-emoji        give your own custom emoji to everyone in the room
 *   clean-up-emoji     take out your copies of emoji the room has, too
 *   mute-room          a room never notifies on this device, or does again
 *   room-address       the open room's addresses: add NAME, remove NAME, main
 *                      NAME (or none), publish NAME, unpublish NAME
 *   toggle-room-media  the open room's pictures stay hidden until clicked, or not
 *   mute-space         a space's rooms never notify on this device, or do again
 *   reply-last         reply to the newest message from someone else
 *   edit-last          edit your newest editable message
 *   sticker-picker     C-c i s: the room's stickers, with their images; RET
 *                      sends the one chosen
 *   keyboard-quit      C-g: "Quit"
 *   search-room        C-c s: search the open room as you type; RET jumps;
 *                      says how far back it reached and offers to fetch older
 *                      messages while the prompt stays open
 *   search-all         C-c S: the same over every room
 *   find-attachments   C-c f: the same, attachments only
 *   query              C-c q: the query pane (::open-query)
 *   saved-queries      SPC s h: a saved query (search.saved) in the pane
 *   query-history      a past query in the pane
 *   reindex-room       rebuild the open room's search index
 *   backfill-room      fetch older history of the open room, then index
 *   smart-folder       open a smart folder (/folder; lattice-smart-folders.c)
 *   smart-folder-new   a smart folder from a query (C-c C-f in the query pane)
 *   smart-folder-edit, smart-folder-delete, smart-folder-watch
 *
 * The frontends register the rest (send-message, clear-message, scroll
 * keys, panes, preferences, quit, ...) with lattice_commands_register(),
 * and act on ::open-room, ::attach-file, ::focus-composer,
 * ::composer-text, ::open-event and ::open-query, which the library's commands emit for what only a
 * frontend can do (show a room; put a file in the composer, where its
 * caption is typed; give the composer the keyboard; put a message being
 * edited in it).  A bound command no frontend
 * registered says so in the minibuffer.
 *
 * The room the commands act on (attach to, export, save from) is the one
 * the frontend shows: lattice_commands_set_room_id().
 */

#include "lattice.h"
#include "keys/lattice-commands-private.h"
#include "config/lattice-config-private.h"

#include <string.h>

#define MAX_ATTACHMENTS (200)

typedef struct
{
	gchar              *name;
	gchar              *description;
	LatticeCommandFunc  func;
	gpointer            data;
	GDestroyNotify      destroy;
} Command;

struct _LatticeCommands
{
	GObject            parent_instance;

	LatticeApp        *app;          /* weak */
	LatticeMinibuffer *minibuffer;   /* ref */
	LatticeKeymap     *keymap;       /* ref */
	GHashTable        *commands;     /* name -> Command* */
	gchar             *room_id;
	gpointer           search;       /* the open search prompt's Search, or NULL (not owned) */
	gboolean           headless;     /* lattice_commands_new_headless(): nobody answers a prompt */
};

G_DEFINE_FINAL_TYPE(LatticeCommands, lattice_commands, G_TYPE_OBJECT)

enum
{
	SIGNAL_OPEN_ROOM,
	SIGNAL_ATTACH_FILE,
	SIGNAL_FOCUS_COMPOSER,
	SIGNAL_COMPOSER_TEXT,
	SIGNAL_OPEN_EVENT,
	SIGNAL_OPEN_QUERY,
	SIGNAL_COPY_TEXT,
	SIGNAL_SHOW_TEXT,
	SIGNAL_OPEN_THREAD,
	SIGNAL_AI_CONFIRM,
	SIGNAL_AI_RESULT,
	SIGNAL_AI_STARTED,
	SIGNAL_AI_DELTA,
	SIGNAL_AI_FAILED,
	SIGNAL_PROPOSE_QUERY,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void
command_free(
	gpointer data
){
	Command *c = data;

	if (c->destroy != NULL && c->data != NULL)
		c->destroy(c->data);
	g_free(c->name);
	g_free(c->description);
	g_free(c);
}

static void
lattice_commands_dispose(
	GObject *object
){
	LatticeCommands *self = LATTICE_COMMANDS(object);

	if (self->app != NULL)
	{
		g_object_remove_weak_pointer(G_OBJECT(self->app), (gpointer *)&self->app);
		self->app = NULL;
	}
	if (self->commands != NULL)
		g_hash_table_remove_all(self->commands);
	g_clear_object(&self->minibuffer);
	g_clear_object(&self->keymap);
	G_OBJECT_CLASS(lattice_commands_parent_class)->dispose(object);
}

static void
lattice_commands_finalize(
	GObject *object
){
	LatticeCommands *self = LATTICE_COMMANDS(object);

	g_hash_table_unref(self->commands);
	g_free(self->room_id);
	G_OBJECT_CLASS(lattice_commands_parent_class)->finalize(object);
}

static void
lattice_commands_class_init(
	LatticeCommandsClass *klass
){
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->dispose = lattice_commands_dispose;
	object_class->finalize = lattice_commands_finalize;

	/**
	 * LatticeCommands::open-room:
	 * @self: the registry
	 * @room_id: the room chosen (switch-room, find-file)
	 *
	 * The frontend shows the room.
	 */
	signals[SIGNAL_OPEN_ROOM] = g_signal_new("open-room", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                         NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::attach-file:
	 * @self: the registry
	 * @path: an existing regular file, the home directory expanded
	 *
	 * The frontend attaches the file to the open room's composer (where
	 * the caption is typed and the message sent).
	 */
	signals[SIGNAL_ATTACH_FILE] = g_signal_new("attach-file", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::focus-composer:
	 * @self: the registry
	 *
	 * The open room's composer takes the keyboard (a reply was started).
	 */
	signals[SIGNAL_FOCUS_COMPOSER] = g_signal_new("focus-composer", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                              NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * LatticeCommands::composer-text:
	 * @self: the registry
	 * @text: the text
	 *
	 * The open room's composer shows @text and takes the keyboard (a
	 * message being edited: edit-last).
	 */
	signals[SIGNAL_COMPOSER_TEXT] = g_signal_new("composer-text", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::open-event:
	 * @self: the registry
	 * @room_id: the message's room
	 * @event_id: the message
	 * @ts_ms: when it was sent (ms), for lattice_app_reveal_event_async()
	 *
	 * A search result was chosen: the frontend shows the room, loads its
	 * history back to the message (lattice_app_reveal_event_async()) and
	 * scrolls to it, highlighted.
	 */
	signals[SIGNAL_OPEN_EVENT] = g_signal_new("open-event", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                          NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_INT64);

	/**
	 * LatticeCommands::open-query:
	 * @self: the registry
	 * @query: the query to show ("" for an empty pane)
	 *
	 * The frontend opens its query pane with @query, and runs it when it
	 * is not empty (the query command, a saved or past query, RET on a
	 * search that is not a list of messages).  One that a model wrote
	 * comes with #LatticeCommands::propose-query instead.
	 */
	signals[SIGNAL_OPEN_QUERY] = g_signal_new("open-query", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                          NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::copy-text:
	 * @self: the registry
	 * @text: the text
	 *
	 * The frontend puts @text on the clipboard (message-actions: Copy
	 * text, as Markdown or org, Copy link, Share).
	 */
	signals[SIGNAL_COPY_TEXT] = g_signal_new("copy-text", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                         NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::show-text:
	 * @self: the registry
	 * @title: what it is ("Message source", "Share message")
	 * @text: the text, several lines (a QR code drawn in block
	 *   characters, in Share's)
	 *
	 * The frontend shows @text to read and select, until it is closed.
	 */
	signals[SIGNAL_SHOW_TEXT] = g_signal_new("show-text", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                         NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * LatticeCommands::open-thread:
	 * @self: the registry
	 * @room_id: the room
	 * @root_id: the thread's first message
	 *
	 * The frontend shows the thread, its composer replying in it
	 * (message-actions: Reply in thread).
	 */
	signals[SIGNAL_OPEN_THREAD] = g_signal_new("open-thread", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                           NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);

	/**
	 * LatticeCommands::ai-confirm:
	 * @self: the registry
	 * @confirmation: what to ask, in one or two steps
	 *
	 * An AI request needs the user's agreement first.  A frontend shows
	 * each step (the second, for an encrypted room and a remote model,
	 * headed "ARE YOU REALLY SURE!?") as a dialog with its accept button
	 * and a Cancel that is the default, then calls
	 * lattice_commands_ai_answer() once, and returns %TRUE.  Unhandled,
	 * the steps are asked in the minibuffer.
	 *
	 * Returns: %TRUE when the frontend asks
	 */
	signals[SIGNAL_AI_CONFIRM] = g_signal_new("ai-confirm", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                          g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 1,
	                                          LATTICE_TYPE_AI_CONFIRMATION);

	/**
	 * LatticeCommands::ai-result:
	 * @self: the registry
	 * @result: the answer
	 *
	 * An AI request answered.  A frontend shows the text (as text, never
	 * markup) with where it came from (lattice_ai_result_describe_source())
	 * and any notice, and offers Copy; a rephrased draft also Replace,
	 * action items Capture.  Unhandled, it is shown as ::show-text.
	 *
	 * Returns: %TRUE when the frontend shows it
	 */
	/**
	 * LatticeCommands::ai-started:
	 * @self: the registry
	 * @request: what is being asked
	 * @destination: where it goes ("Ollama · gemma4:e4b (local)")
	 *
	 * An AI request was sent.  A frontend shows a place for its answer
	 * (the GTK side pane, the terminal overlay), with a Stop
	 * (lattice_commands_ai_stop()).
	 */
	signals[SIGNAL_AI_STARTED] = g_signal_new("ai-started", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                          NULL, NULL, NULL, G_TYPE_NONE, 2, LATTICE_TYPE_AI_REQUEST,
	                                          G_TYPE_STRING);

	/**
	 * LatticeCommands::ai-delta:
	 * @self: the registry
	 * @text: the next piece of the answer (cleaned; show it as text)
	 *
	 * The running request's answer, as the model writes it.
	 */
	signals[SIGNAL_AI_DELTA] = g_signal_new("ai-delta", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                        NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::ai-failed:
	 * @self: the registry
	 * @message: why ("" when it was stopped)
	 *
	 * The running request ended without an answer.
	 */
	signals[SIGNAL_AI_FAILED] = g_signal_new("ai-failed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
	                                         NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/**
	 * LatticeCommands::propose-query:
	 * @self: the registry
	 * @query: a query that a model wrote, checked to be LQL
	 *
	 * The frontend opens its query pane with @query and does not run it:
	 * the user reads it first and runs it, or not.  Unhandled, it is shown
	 * as text (#LatticeCommands::show-text).
	 *
	 * Returns: %TRUE when a frontend shows it
	 */
	signals[SIGNAL_PROPOSE_QUERY] = g_signal_new("propose-query", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                             g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 1,
	                                             G_TYPE_STRING);

	signals[SIGNAL_AI_RESULT] = g_signal_new("ai-result", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
	                                         g_signal_accumulator_true_handled, NULL, NULL, G_TYPE_BOOLEAN, 1,
	                                         LATTICE_TYPE_AI_RESULT);
}

static void
lattice_commands_init(
	LatticeCommands *self
){
	self->commands = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, command_free);
}

/* ── helpers ─────────────────────────────────────────────────────────── */

static void
say(
	LatticeCommands *self,
	const gchar     *text
){
	lattice_minibuffer_message(self->minibuffer, text);
}

/* @path with a leading "~/" expanded. */
static gchar *
expand_home(
	const gchar *path
){
	if (g_str_has_prefix(path, "~/"))
		return g_build_filename(g_get_home_dir(), path + 2, NULL);
	if (strcmp(path, "~") == 0)
		return g_strdup(g_get_home_dir());
	return g_strdup(path);
}

/* @path with the home directory written as "~" (shown, offered). */
static gchar *
abbreviate_home(
	const gchar *path
){
	const gchar *home = g_get_home_dir();
	gsize n = strlen(home);

	if (n > 1 && g_str_has_prefix(path, home) && (path[n] == '/' || path[n] == '\0'))
		return g_strconcat("~", path + n, NULL);
	return g_strdup(path);
}

/* The room the commands act on, or NULL with a message. */
static LatticeRoom *
current_room(
	LatticeCommands *self,
	const gchar     *doing
){
	LatticeRoom *room = (self->app != NULL && self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id)
	                                                                 : NULL;

	if (room == NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Open a room to %s", doing);

		say(self, text);
	}
	return room;
}

/* A yes / no question; @yes runs with @data on yes. */
typedef struct
{
	LatticeCommands *self;
	void           (*yes)(gpointer data);
	gpointer         data;
	GDestroyNotify   destroy;
} Question;

static void
question_free(
	gpointer p
){
	Question *q = p;

	if (q->destroy != NULL && q->data != NULL)
		q->destroy(q->data);
	g_object_unref(q->self);
	g_free(q);
}

static void
on_answer(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Question *q = user_data;

	(void)candidate;
	if (g_strcmp0(value, "yes") == 0)
		q->yes(q->data);
	else if (value != NULL)
		say(q->self, "Not done");
}

static void
ask_yes_no(
	LatticeCommands *self,
	const gchar     *question,
	void           (*yes)(gpointer data),
	gpointer         data,
	GDestroyNotify   destroy
){
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	Question *q = g_new0(Question, 1);

	q->self = g_object_ref(self);
	q->yes = yes;
	q->data = data;
	q->destroy = destroy;
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "no", NULL, "no"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "yes", NULL, "yes"));
	lattice_minibuffer_read(self->minibuffer, question, NULL, choices, NULL, NULL, NULL, TRUE, on_answer, q,
	                        question_free);
}

/* ── rooms ───────────────────────────────────────────────────────────── */

static gint
compare_rooms(
	gconstpointer a,
	gconstpointer b
){
	LatticeRoomListItem *x = *(LatticeRoomListItem * const *)a;
	LatticeRoomListItem *y = *(LatticeRoomListItem * const *)b;
	gint64 tx = lattice_room_list_item_get_last_activity(x);
	gint64 ty = lattice_room_list_item_get_last_activity(y);

	return tx > ty ? -1 : (tx < ty ? 1 : 0);
}

/**
 * lattice_commands_room_candidates:
 * @self: a #LatticeCommands
 *
 * The rooms as candidates: most recent activity first, the room shown
 * now last; the detail is the unread count and the last message.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the rooms
 */
GPtrArray *
lattice_commands_room_candidates(
	LatticeCommands *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
	LatticeRoomListModel *rooms;
	LatticeCandidate *current = NULL;
	guint i;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), out);
	rooms = self->app != NULL ? lattice_app_get_rooms(self->app) : NULL;
	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(G_LIST_MODEL(rooms)); i++)
	{
		g_autoptr(GObject) item = g_list_model_get_item(G_LIST_MODEL(rooms), i);

		/* rooms only: a smart folder's row is not one (C-c F opens those) */
		if (LATTICE_IS_ROOM_LIST_ITEM(item) &&
		    lattice_room_list_item_get_smart_folder_id(LATTICE_ROOM_LIST_ITEM(item)) == NULL)
			g_ptr_array_add(items, g_steal_pointer(&item));
	}
	g_ptr_array_sort(items, compare_rooms);
	for (i = 0; i < items->len; i++)
	{
		LatticeRoomListItem *item = g_ptr_array_index(items, i);
		const gchar *last = lattice_room_list_item_get_last_message(item);
		guint unread = lattice_room_list_item_get_unread_count(item);
		g_autofree gchar *detail = NULL;
		LatticeCandidate *c;

		if (unread > 0)
			detail = g_strdup_printf("%u unread \xc2\xb7 %s", unread, last != NULL ? last : "");
		else if (lattice_room_list_item_get_unread(item))
			detail = g_strdup_printf("unread \xc2\xb7 %s", last != NULL ? last : "");
		else
			detail = g_strdup(last);
		c = lattice_candidate_new(LATTICE_CANDIDATE_ROOM, lattice_room_list_item_get_name(item), detail,
		                          lattice_room_list_item_get_room_id(item));
		if (g_strcmp0(lattice_room_list_item_get_room_id(item), self->room_id) == 0)
			current = c;
		else
			g_ptr_array_add(out, c);
	}
	if (current != NULL)
		g_ptr_array_add(out, current);
	return out;
}

static void
on_room_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;

	if (value != NULL && candidate != NULL && lattice_candidate_get_kind(candidate) == LATTICE_CANDIDATE_ROOM)
		g_signal_emit(self, signals[SIGNAL_OPEN_ROOM], 0, value);
}

static void
cmd_switch_room(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) rooms = lattice_commands_room_candidates(self);

	(void)user_data;
	lattice_minibuffer_read(self->minibuffer, "Switch to room:", argument, rooms, NULL, NULL, NULL, TRUE,
	                        on_room_chosen, g_object_ref(self), g_object_unref);
}

/* ── files ───────────────────────────────────────────────────────────── */

/* Emits ::attach-file for @typed (a path as typed), or says why not. */
/*
 * PathCheck:
 * What the disk says about a path the user typed, asked asynchronously:
 * its type (G_FILE_TYPE_UNKNOWN when there is nothing there).
 */
typedef void (*PathChecked)(LatticeCommands *self, GFileType type, gpointer data);

typedef struct
{
	LatticeCommands *self;
	PathChecked      done;
	gpointer         data;
	GDestroyNotify   destroy;
} PathCheck;

static void
on_path_checked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PathCheck *check = user_data;
	g_autoptr(GFileInfo) info = NULL;

	info = g_file_query_info_finish(G_FILE(source), result, NULL);
	check->done(check->self, info != NULL ? g_file_info_get_file_type(info) : G_FILE_TYPE_UNKNOWN, check->data);
	if (check->destroy != NULL)
		check->destroy(check->data);
	g_object_unref(check->self);
	g_free(check);
}

/* asks the disk about @path off the main loop; @done hears the answer */
static void
check_path(
	LatticeCommands *self,
	const gchar     *path,
	PathChecked      done,
	gpointer         data,
	GDestroyNotify   destroy
){
	g_autoptr(GFile) file = g_file_new_for_path(path);
	PathCheck *check;

	check = g_new0(PathCheck, 1);
	check->self = g_object_ref(self);
	check->done = done;
	check->data = data;
	check->destroy = destroy;
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT, NULL,
	                        on_path_checked, check);
}

static void
on_attach_checked(
	LatticeCommands *self,
	GFileType        type,
	gpointer         data
){
	const gchar *path = data;

	if (type != G_FILE_TYPE_REGULAR)
	{
		g_autofree gchar *text = g_strdup_printf("No such file: %s", path);

		say(self, text);
		return;
	}
	g_signal_emit(self, signals[SIGNAL_ATTACH_FILE], 0, path);
}

static void
attach(
	LatticeCommands *self,
	const gchar     *typed
){
	gchar *path;

	if (current_room(self, "attach a file") == NULL)
		return;
	path = expand_home(typed);

	check_path(self, path, on_attach_checked, path, g_free);
}


static void
cmd_find_file(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
);

static void
on_attach_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (value != NULL && *value != '\0')
		attach(user_data, value);
}

/* find-file and attach-file: file names from "~/"; the file chosen is
 * attached to the room. */
static void
cmd_find_file(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (current_room(self, "attach a file") == NULL)
		return;
	lattice_minibuffer_read(self->minibuffer, "Find file:", argument != NULL ? argument : "~/", NULL,
	                        lattice_minibuffer_complete_files_async,
	                        lattice_minibuffer_file_completion_new(self->minibuffer),
	                        lattice_minibuffer_file_completion_free, FALSE, on_attach_chosen, g_object_ref(self),
	                        g_object_unref);
}

/* ── save: the chat ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeCommands     *self;
	gchar               *room_id;
	LatticeExportFormat  format;
	gchar               *path;       /* expanded */
	gboolean             confirmed;
} SaveChat;

static void
save_chat_free(
	gpointer p
){
	SaveChat *s = p;

	g_object_unref(s->self);
	g_free(s->room_id);
	g_free(s->path);
	g_free(s);
}

static void
on_chat_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveChat *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *shown = abbreviate_home(s->path);
	g_autofree gchar *text = NULL;
	guint n = 0;

	if (lattice_room_export_finish(LATTICE_ROOM(source), result, &n, &error))
		text = g_strdup_printf("Wrote %s (%u events)", shown, n);
	else
		text = g_strdup_printf("Could not save the chat: %s", error->message);
	say(s->self, text);
	save_chat_free(s);
}

/* Writes the export (every question answered). */
static void
save_chat_run(
	gpointer data
){
	SaveChat *s = data;
	SaveChat *run;
	LatticeRoom *room = s->self->app != NULL ? lattice_app_get_room(s->self->app, s->room_id) : NULL;
	g_autoptr(LatticeExportOptions) options = lattice_export_options_new();

	if (room == NULL)
	{
		say(s->self, "The room is gone");
		return;
	}
	lattice_export_options_set_confirmed(options, s->confirmed);
	run = g_new0(SaveChat, 1);
	run->self = g_object_ref(s->self);
	run->room_id = g_strdup(s->room_id);
	run->format = s->format;
	run->path = g_strdup(s->path);
	say(s->self, "Saving the chat\xe2\x80\xa6");
	lattice_room_export_async(room, s->format, s->path, options, NULL, on_chat_written, run);
}

/* The overwrite question answered (or not needed): the encrypted one. */
static void
save_chat_confirm_encryption(
	gpointer data
){
	SaveChat *s = data;
	LatticeRoom *room = s->self->app != NULL ? lattice_app_get_room(s->self->app, s->room_id) : NULL;
	SaveChat *copy;

	if (room == NULL || !lattice_room_export_needs_confirmation(room))
	{
		save_chat_run(s);
		return;
	}
	copy = g_new0(SaveChat, 1);
	copy->self = g_object_ref(s->self);
	copy->room_id = g_strdup(s->room_id);
	copy->format = s->format;
	copy->path = g_strdup(s->path);
	copy->confirmed = TRUE;
	ask_yes_no(s->self, "The room is end-to-end encrypted: the file is not. Save the plaintext?", save_chat_run, copy,
	           save_chat_free);
}

/* the disk answered for the chat's file: refuse, ask, or save */
static void
on_chat_path_checked(
	LatticeCommands *self,
	GFileType        type,
	gpointer         data
){
	SaveChat *next = data;

	if (type == G_FILE_TYPE_DIRECTORY)
	{
		say(self, "That is a directory: name a file");
		save_chat_free(next);
		return;
	}
	if (type != G_FILE_TYPE_UNKNOWN)
	{
		g_autofree gchar *question = g_strdup_printf("%s exists; overwrite it?", next->path);

		ask_yes_no(self, question, save_chat_confirm_encryption, next, save_chat_free);
		return;
	}
	save_chat_confirm_encryption(next);
	save_chat_free(next);
}

static void
on_chat_path(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	SaveChat *s = user_data;
	SaveChat *next;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	next = g_new0(SaveChat, 1);
	next->self = g_object_ref(s->self);
	next->room_id = g_strdup(s->room_id);
	next->format = s->format;
	next->path = expand_home(value);
	/* what is there is asked of the disk off the main loop */
	check_path(s->self, next->path, on_chat_path_checked, next, NULL);
}

static void
on_chat_format(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	SaveChat *s = user_data;
	SaveChat *next;
	LatticeRoom *room;
	g_autofree gchar *name = NULL;
	g_autofree gchar *initial = NULL;
	g_autofree gchar *dir = NULL;
	const gchar *documents;

	(void)candidate;
	if (value == NULL)
		return;
	room = s->self->app != NULL ? lattice_app_get_room(s->self->app, s->room_id) : NULL;
	if (room == NULL)
		return;
	next = g_new0(SaveChat, 1);
	next->self = g_object_ref(s->self);
	next->room_id = g_strdup(s->room_id);
	if (!lattice_export_format_from_string(value, &next->format))
		next->format = LATTICE_EXPORT_FORMAT_ORG;
	name = lattice_room_export_suggest_filename(room, next->format);
	documents = g_get_user_special_dir(G_USER_DIRECTORY_DOCUMENTS);
	dir = abbreviate_home(documents != NULL ? documents : g_get_home_dir());
	initial = g_build_filename(dir, name, NULL);
	lattice_minibuffer_read(s->self->minibuffer, "Save the chat to:", initial, NULL,
	                        lattice_minibuffer_complete_files_async,
	                        lattice_minibuffer_file_completion_new(s->self->minibuffer),
	                        lattice_minibuffer_file_completion_free, FALSE, on_chat_path, next, save_chat_free);
}

static void
save_chat(
	LatticeCommands *self
){
	g_autoptr(GPtrArray) formats = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	SaveChat *s;

	if (current_room(self, "save its chat") == NULL)
		return;
	g_ptr_array_add(formats, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "org",
	                                               "an org-mode document: a heading per day", "org"));
	g_ptr_array_add(formats, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "html",
	                                               "one self-contained web page", "html"));
	g_ptr_array_add(formats, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "json",
	                                               "the Matrix events as received", "json"));
	g_ptr_array_add(formats, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "text",
	                                               "plain text, one line per message: for any text editor", "text"));
	s = g_new0(SaveChat, 1);
	s->self = g_object_ref(self);
	s->room_id = g_strdup(self->room_id);
	lattice_minibuffer_read(self->minibuffer, "Save the chat as:", NULL, formats, NULL, NULL, NULL, TRUE,
	                        on_chat_format, s, save_chat_free);
}

/* ── save: an attachment ─────────────────────────────────────────────── */

typedef struct
{
	LatticeCommands *self;
	gchar           *mxc;     /* an attachment's mxc://, or a video link's page */
	gchar           *path;    /* expanded */
	gboolean         video;   /* a video link: downloaded with yt-dlp */
} SaveMedia;

static void
save_media_free(
	gpointer p
){
	SaveMedia *s = p;

	g_object_unref(s->self);
	g_free(s->mxc);
	g_free(s->path);
	g_free(s);
}

static void
on_media_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveMedia *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *shown = abbreviate_home(s->path);
	g_autofree gchar *text = NULL;

	if (g_file_replace_contents_finish(G_FILE(source), result, NULL, &error))
		text = g_strdup_printf("Wrote %s", shown);
	else
		text = g_strdup_printf("Could not save %s: %s", shown, error->message);
	say(s->self, text);
	save_media_free(s);
}

static void
on_media_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveMedia *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, NULL, &error);
	g_autoptr(GFile) file = NULL;

	if (bytes == NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Could not download it: %s", error->message);

		say(s->self, text);
		save_media_free(s);
		return;
	}
	file = g_file_new_for_path(s->path);
	g_file_replace_contents_bytes_async(file, bytes, NULL, FALSE, G_FILE_CREATE_PRIVATE | G_FILE_CREATE_REPLACE_DESTINATION,
	                                    NULL, on_media_written, s);
}

/* a video link, downloaded by yt-dlp: where it went */
static void
on_video_downloaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	SaveMedia *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *written = lattice_video_download_finish(result, &error);
	g_autofree gchar *text = NULL;

	(void)source;
	if (written != NULL)
	{
		g_autofree gchar *shown = abbreviate_home(written);

		text = g_strdup_printf("Wrote %s", shown);
	}
	else
		text = g_strdup_printf("Could not download the video: %s", error->message);
	say(s->self, text);
	save_media_free(s);
}

static void
save_media_run(
	gpointer data
){
	SaveMedia *s = data;
	SaveMedia *run;

	if (s->self->app == NULL)
		return;
	run = g_new0(SaveMedia, 1);
	run->self = g_object_ref(s->self);
	run->mxc = g_strdup(s->mxc);
	run->path = g_strdup(s->path);
	run->video = s->video;
	if (s->video)
	{
		say(s->self, "Downloading the video with yt-dlp\xe2\x80\xa6");
		lattice_video_download_async(s->self->app, s->mxc, s->path, NULL, on_video_downloaded, run);
		return;
	}
	say(s->self, "Downloading\xe2\x80\xa6");
	lattice_app_download_media_async(s->self->app, s->mxc, 0, 0, NULL, on_media_downloaded, run);
}

/* the disk answered for the attachment's file: refuse, ask, or save */
static void
on_media_path_checked(
	LatticeCommands *self,
	GFileType        type,
	gpointer         data
){
	SaveMedia *next = data;

	if (type == G_FILE_TYPE_DIRECTORY)
	{
		say(self, "That is a directory: name a file");
		save_media_free(next);
		return;
	}
	if (type != G_FILE_TYPE_UNKNOWN)
	{
		g_autofree gchar *question = g_strdup_printf("%s exists; overwrite it?", next->path);

		ask_yes_no(self, question, save_media_run, next, save_media_free);
		return;
	}
	save_media_run(next);
	save_media_free(next);
}

static void
on_media_path(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	SaveMedia *s = user_data;
	SaveMedia *next;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	next = g_new0(SaveMedia, 1);
	next->self = g_object_ref(s->self);
	next->mxc = g_strdup(s->mxc);
	next->path = expand_home(value);
	next->video = s->video;
	/* what is there is asked of the disk off the main loop */
	check_path(s->self, next->path, on_media_path_checked, next, NULL);
}

/* A file name safe to write: no directory parts, no leading dot. */
static gchar *
safe_name(
	const gchar *name
){
	g_autofree gchar *base = g_path_get_basename(name != NULL && *name != '\0' ? name : "attachment");
	gchar *p;

	for (p = base; *p != '\0'; p++)
		if (*p == '/' || *p == '\\' || (guchar)*p < 0x20)
			*p = '_';
	if (base[0] == '.' || base[0] == '\0')
		return g_strconcat("attachment", base, NULL);
	return g_steal_pointer(&base);
}

/**
 * lattice_commands_save_video:
 * @self: a #LatticeCommands
 * @page_url: a video link (YouTube, X, ...)
 *
 * Asks where to save the video on @page_url (in Downloads, named after
 * the site and the video), asks before replacing a file, then downloads
 * it with yt-dlp (lattice_video_download_async()) and says where it
 * went.  C-x C-s offers the room's video links; a frontend's download
 * button calls this.
 */
void
lattice_commands_save_video(
	LatticeCommands *self,
	const gchar     *page_url
){
	SaveMedia *s;
	g_autofree gchar *name = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *initial = NULL;
	const gchar *downloads;

	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	g_return_if_fail(page_url != NULL);
	if (!g_str_has_prefix(page_url, "https://") && !g_str_has_prefix(page_url, "http://"))
	{
		say(self, "Only http(s) video links can be downloaded");
		return;
	}
	s = g_new0(SaveMedia, 1);
	s->self = g_object_ref(self);
	s->mxc = g_strdup(page_url);
	s->video = TRUE;
	name = lattice_video_suggest_filename(page_url);
	downloads = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
	dir = abbreviate_home(downloads != NULL ? downloads : g_get_home_dir());
	initial = g_build_filename(dir, name, NULL);
	lattice_minibuffer_read(self->minibuffer, "Save the video to:", initial, NULL,
	                        lattice_minibuffer_complete_files_async,
	                        lattice_minibuffer_file_completion_new(self->minibuffer),
	                        lattice_minibuffer_file_completion_free, FALSE, on_media_path, s, save_media_free);
}

/* A room message's video link (media.video.sites) as a candidate, or NULL. */
static LatticeCandidate *
video_link_candidate(
	LatticeTimelineItem *item,
	const gchar * const *sites
){
	g_autofree gchar *url = lattice_video_link_find(lattice_timeline_item_get_body(item), sites);
	g_autofree gchar *site = NULL;
	g_autofree gchar *when = NULL;
	g_autofree gchar *detail = NULL;

	if (url == NULL)
		return NULL;
	site = lattice_video_link_site_name(url);
	when = lattice_text_time_label(lattice_timeline_item_get_timestamp(item), LATTICE_TIME_FORMAT_24H);
	detail = g_strdup_printf("%s video \xc2\xb7 %s \xc2\xb7 %s", site != NULL ? site : "linked",
	                         lattice_timeline_item_get_sender_name(item), when);
	return lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, url, detail, url);
}

static void
on_media_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;

	if (value == NULL || candidate == NULL)
		return;
	/* a video link: yt-dlp downloads it */
	if (g_str_has_prefix(value, "https://") || g_str_has_prefix(value, "http://"))
		lattice_commands_save_video(self, value);
	else
		lattice_commands_save_attachment(self, value, lattice_candidate_get_label(candidate));
}

/**
 * lattice_commands_save_attachment:
 * @self: a #LatticeCommands
 * @mxc: the attachment's `mxc://` address, from a timeline item
 * @name: (nullable): its file name, a stranger's: only its last part is
 *   used, without control characters or a leading dot
 *
 * Asks where to save the original (in Downloads, as @name), asks before
 * replacing a file, downloads it there and says where it went.
 */
void
lattice_commands_save_attachment(
	LatticeCommands *self,
	const gchar     *mxc,
	const gchar     *name
){
	SaveMedia *s;
	g_autofree gchar *safe = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *initial = NULL;
	const gchar *downloads;

	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	if (mxc == NULL || !g_str_has_prefix(mxc, "mxc://"))
	{
		say(self, "There is nothing to save");
		return;
	}
	s = g_new0(SaveMedia, 1);
	s->self = g_object_ref(self);
	s->mxc = g_strdup(mxc);
	safe = safe_name(name);
	downloads = g_get_user_special_dir(G_USER_DIRECTORY_DOWNLOAD);
	dir = abbreviate_home(downloads != NULL ? downloads : g_get_home_dir());
	initial = g_build_filename(dir, safe, NULL);
	lattice_minibuffer_read(self->minibuffer, "Save the attachment to:", initial, NULL,
	                        lattice_minibuffer_complete_files_async,
	                        lattice_minibuffer_file_completion_new(self->minibuffer),
	                        lattice_minibuffer_file_completion_free, FALSE, on_media_path, s, save_media_free);
}

/* The room's attachments and linked videos, newest first (with
 * @videos_only, the linked videos alone). */
static GPtrArray *
attachment_candidates(
	LatticeCommands *self,
	gboolean         videos_only
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	GListModel *timeline = (self->app != NULL && self->room_id != NULL)
	                       ? G_LIST_MODEL(lattice_app_get_timeline(self->app, self->room_id)) : NULL;
	g_auto(GStrv) sites = self->app != NULL
	                      ? lattice_config_get_string_list(lattice_app_get_config(self->app), "media.video.sites") : NULL;
	guint n;
	guint i;

	n = timeline != NULL ? g_list_model_get_n_items(timeline) : 0;
	for (i = n; i > 0 && out->len < MAX_ATTACHMENTS; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, i - 1);
		LatticeTimelineItemKind kind;
		LatticeCandidate *link;
		const gchar *mxc;
		const gchar *name;
		g_autofree gchar *when = NULL;
		g_autofree gchar *size = NULL;
		g_autofree gchar *detail = NULL;

		kind = lattice_timeline_item_get_kind(item);
		/* a linked video (YouTube, X, ...) is saved like an attachment,
		 * downloaded with yt-dlp; videos_only leaves the rest out */
		link = (kind == LATTICE_TIMELINE_ITEM_KIND_TEXT || kind == LATTICE_TIMELINE_ITEM_KIND_NOTICE)
		       ? video_link_candidate(item, (const gchar * const *)sites) : NULL;
		if (link != NULL)
		{
			g_ptr_array_add(out, link);
			continue;
		}
		if (videos_only)
			continue;
		if (kind != LATTICE_TIMELINE_ITEM_KIND_IMAGE && kind != LATTICE_TIMELINE_ITEM_KIND_FILE &&
		    kind != LATTICE_TIMELINE_ITEM_KIND_VIDEO && kind != LATTICE_TIMELINE_ITEM_KIND_AUDIO &&
		    kind != LATTICE_TIMELINE_ITEM_KIND_STICKER)
			continue;
		mxc = lattice_timeline_item_get_media_mxc(item);
		if (mxc == NULL)
			continue;
		name = lattice_timeline_item_get_media_filename(item);
		if (name == NULL || *name == '\0')
			name = lattice_timeline_item_get_body(item);
		when = lattice_text_time_label(lattice_timeline_item_get_timestamp(item), LATTICE_TIME_FORMAT_24H);
		size = lattice_timeline_item_get_media_size(item) > 0
		       ? lattice_text_format_size(lattice_timeline_item_get_media_size(item)) : g_strdup("");
		detail = g_strdup_printf("%s \xc2\xb7 %s %s", lattice_timeline_item_get_sender_name(item), when, size);
		g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_FILE, name != NULL ? name : "attachment",
		                                           g_strstrip(detail), mxc));
	}
	return out;
}

static void
save_attachment(
	LatticeCommands *self
){
	g_autoptr(GPtrArray) files = NULL;

	if (current_room(self, "save an attachment") == NULL)
		return;
	files = attachment_candidates(self, FALSE);
	if (files->len == 0)
	{
		say(self, "No attachments or video links in this room (loaded so far)");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Save attachment:", NULL, files, NULL, NULL, NULL, TRUE,
	                        on_media_chosen, g_object_ref(self), g_object_unref);
}

/* C-x C-s, Video: one of the room's linked videos, downloaded */
static void
save_video(
	LatticeCommands *self
){
	g_autoptr(GPtrArray) videos = NULL;

	if (current_room(self, "save a video") == NULL)
		return;
	videos = attachment_candidates(self, TRUE);
	if (videos->len == 0)
	{
		say(self, "No video links in this room (loaded so far)");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Save video:", NULL, videos, NULL, NULL, NULL, TRUE,
	                        on_media_chosen, g_object_ref(self), g_object_unref);
}

static void
on_save_what(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (g_strcmp0(value, "chat") == 0)
		save_chat(user_data);
	else if (g_strcmp0(value, "attachment") == 0)
		save_attachment(user_data);
	else if (g_strcmp0(value, "video") == 0)
		save_video(user_data);
}

static void
cmd_save(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) what = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);

	(void)user_data;
	if (current_room(self, "save from it") == NULL)
		return;
	if (g_strcmp0(argument, "chat") == 0 || g_strcmp0(argument, "attachment") == 0 ||
	    g_strcmp0(argument, "video") == 0)
	{
		on_save_what(argument, NULL, self);
		return;
	}
	g_ptr_array_add(what, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Chat history",
	                                            "this room's messages: org, HTML or JSON", "chat"));
	g_ptr_array_add(what, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Attachment",
	                                            "a file, image or video from this room, or a linked video, newest first",
	                                            "attachment"));
	g_ptr_array_add(what, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Video",
	                                            "a video linked in this room (YouTube, X, ...), downloaded with yt-dlp",
	                                            "video"));
	lattice_minibuffer_read(self->minibuffer, "Save:", NULL, what, NULL, NULL, NULL, TRUE, on_save_what,
	                        g_object_ref(self), g_object_unref);
}

/* ── M-x and help ────────────────────────────────────────────────────── */

static void
on_command_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (value != NULL && *value != '\0')
		lattice_commands_run(user_data, value);
}

static void
cmd_execute(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) list = lattice_commands_list(self);

	(void)user_data;
	lattice_minibuffer_read(self->minibuffer, "M-x", argument, list, NULL, NULL, NULL, FALSE, on_command_chosen,
	                        g_object_ref(self), g_object_unref);
}

static void
cmd_describe_bindings(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) all = lattice_keymap_list_bindings(self->keymap);
	g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	guint i;

	(void)argument;
	(void)user_data;
	for (i = 0; i < all->len; i++)
	{
		LatticeKeyHint *h = g_ptr_array_index(all, i);

		g_ptr_array_add(list, lattice_candidate_new(LATTICE_CANDIDATE_COMMAND, lattice_key_hint_get_key(h),
		                                            lattice_key_hint_get_description(h),
		                                            lattice_key_hint_get_description(h)));
	}
	lattice_minibuffer_read(self->minibuffer, "Keys:", NULL, list, NULL, NULL, NULL, TRUE, on_command_chosen,
	                        g_object_ref(self), g_object_unref);
}

static void
cmd_next_theme(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GListModel) themes = NULL;
	g_autoptr(LatticeTheme) chosen = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	const gchar *current;
	guint n;
	guint i;
	guint next = 0;

	(void)argument;
	(void)user_data;
	if (self->app == NULL)
		return;
	themes = lattice_app_list_themes(self->app);
	n = g_list_model_get_n_items(themes);
	if (n == 0)
		return;
	current = lattice_theme_get_nick(lattice_app_get_theme(self->app));
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTheme) t = g_list_model_get_item(themes, i);

		if (g_strcmp0(lattice_theme_get_nick(t), current) == 0)
			next = (i + 1) % n;
	}
	chosen = g_list_model_get_item(themes, next);
	if (lattice_app_set_theme(self->app, lattice_theme_get_nick(chosen), &error))
		text = g_strdup_printf("Theme: %s", lattice_theme_get_label(chosen));
	else
		text = g_strdup(error->message);
	say(self, text);
}

static void
cmd_mark_all_read(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autofree gchar *text = NULL;
	guint n;

	(void)argument;
	(void)user_data;
	if (self->app == NULL)
		return;
	n = lattice_app_mark_all_read(self->app, NULL);
	text = n == 1 ? g_strdup("1 room marked read") : g_strdup_printf("%u rooms marked read", n);
	say(self, text);
}

/* ── open-video: a video link in the external player ─────────────────── */

typedef struct
{
	LatticeCommands       *self;
	gchar                 *url;
	LatticeExternalPlayer *player;   /* while asking about the proxy */
} OpenVideo;

static void
open_video_free(
	OpenVideo *o
){
	g_clear_object(&o->player);
	g_object_unref(o->self);
	g_free(o->url);
	g_free(o);
}

/* @o's player was started, or not */
static void
open_video_started(
	OpenVideo *o,
	GError    *error
){
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;

	if (error != NULL)
	{
		say(o->self, error->message);
		return;
	}
	name = lattice_external_player_describe(o->player);
	text = g_strdup_printf("Opening in %s", name);
	say(o->self, text);
}

static void
on_open_video_direct(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	OpenVideo *o = user_data;
	g_autoptr(GError) error = NULL;

	(void)candidate;
	if (g_strcmp0(value, "yes") != 0)
		return;
	(void)lattice_external_player_launch_direct(o->player, o->url, lattice_video_link_start(o->url), &error);
	open_video_started(o, error);
}

/* Starts @o's player; takes @o. */
static void
open_video_launch(
	OpenVideo  *o,
	GListModel *found
){
	g_autoptr(GError) error = NULL;

	o->player = lattice_external_players_choose(found, lattice_app_get_config(o->self->app), &error);
	/* a link that says where to start (?t=90) starts there */
	if (o->player != NULL &&
	    !lattice_external_player_launch_at(o->player, o->url, lattice_video_link_start(o->url), &error) &&
	    g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_autoptr(GPtrArray) answers = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);

		/* around matrix.proxy: only with a yes */
		g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "no", "do not open it", "no"));
		g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "yes", error->message, "yes"));
		lattice_minibuffer_read(o->self->minibuffer, "Open it without your proxy?", NULL, answers, NULL, NULL, NULL,
		                        TRUE, on_open_video_direct, o, (GDestroyNotify)open_video_free);
		return;
	}
	open_video_started(o, error);
	open_video_free(o);
}

/* the players were looked for (off the main loop): the chosen one plays */
static void
on_players_for_video(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	OpenVideo *o = user_data;
	g_autoptr(GListModel) found = NULL;

	(void)source;
	found = lattice_external_players_detect_finish(result, NULL);
	open_video_launch(o, found);
}

static void
on_video_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	OpenVideo *o;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	o = g_new0(OpenVideo, 1);
	o->self = g_object_ref(self);
	o->url = g_strdup(value);
	/* a player that reads pages (mpv: yt-dlp inside) gets the page */
	lattice_external_players_detect_async(NULL, on_players_for_video, o);
}

/* The room's video links (media.video.sites), newest first. */
static GPtrArray *
video_candidates(
	LatticeCommands *self
){
	return attachment_candidates(self, TRUE);
}

/* M-x open-video: pick one of the room's video links (newest first) and
 * it plays in the external player (media.video.external_player) */
static void
cmd_open_video(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) videos = NULL;

	(void)argument;
	(void)user_data;
	if (current_room(self, "open a video") == NULL)
		return;
	videos = video_candidates(self);
	if (videos->len == 0)
	{
		say(self, "No video links in this room (loaded so far)");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Open video:", NULL, videos, NULL, NULL, NULL, TRUE, on_video_chosen,
	                        g_object_ref(self), g_object_unref);
}

/* ── pinned messages ─────────────────────────────────────────────────── */

typedef enum
{
	PIN_SHOW,
	PIN_PIN,
	PIN_UNPIN
} PinWhat;

typedef struct
{
	LatticeCommands       *self;     /* ref */
	LatticePinnedMessages *pins;     /* ref, nullable */
	gchar                 *room_id;
	PinWhat                what;
	gulong                 changed_id;
	guint                  timeout_id;
} PinAsk;

static void
pin_ask_free(
	gpointer data
){
	PinAsk *a = data;

	if (a->pins != NULL && a->changed_id != 0)
		g_signal_handler_disconnect(a->pins, a->changed_id);
	g_clear_handle_id(&a->timeout_id, g_source_remove);
	g_clear_object(&a->pins);
	g_object_unref(a->self);
	g_free(a->room_id);
	g_free(a);
}

typedef struct
{
	LatticeCommands *self;  /* ref */
	gboolean         pinned;
} PinSaid;

static void
on_pin_set(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PinSaid *said = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		say(said->self, said->pinned ? "Pinned" : "Unpinned");
	else
	{
		g_autofree gchar *text = g_strdup_printf("Could not %s it: %s", said->pinned ? "pin" : "unpin",
		                                         error->message);

		say(said->self, text);
	}
	g_object_unref(said->self);
	g_free(said);
}

static void
on_pin_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	PinAsk *a = user_data;
	LatticeRoom *room;
	PinSaid *said;

	(void)candidate;
	if (value == NULL || *value == '\0' || a->self->app == NULL)
		return;
	if (a->what == PIN_SHOW)
	{
		LatticeTimelineItem *item = NULL;
		GListModel *items = lattice_pinned_messages_get_items(a->pins);
		guint i;

		for (i = 0; item == NULL && i < g_list_model_get_n_items(items); i++)
		{
			g_autoptr(LatticeTimelineItem) it = g_list_model_get_item(items, i);

			if (g_strcmp0(lattice_timeline_item_get_event_id(it), value) == 0)
				item = it;
		}
		g_signal_emit(a->self, signals[SIGNAL_OPEN_EVENT], 0, a->room_id, value,
		              item != NULL ? lattice_timeline_item_get_timestamp(item) : (gint64)0);
		return;
	}
	room = lattice_app_get_room(a->self->app, a->room_id);
	if (room == NULL)
		return;
	said = g_new0(PinSaid, 1);
	said->self = g_object_ref(a->self);
	said->pinned = a->what == PIN_PIN;
	lattice_room_set_pinned_async(room, value, said->pinned, NULL, on_pin_set, said);
}

/* a message as a choice: its one line, when it was sent */
static LatticeCandidate *
pin_candidate(
	LatticeCommands     *self,
	LatticeTimelineItem *item
){
	g_autofree gchar *line = lattice_pinned_messages_describe(item);
	g_autofree gchar *when = lattice_text_time_label(lattice_timeline_item_get_timestamp(item), LATTICE_TIME_FORMAT_24H);

	(void)self;
	return lattice_candidate_new(LATTICE_CANDIDATE_MESSAGE, line, when, lattice_timeline_item_get_event_id(item));
}

/* the pins listed (they are in: none still being fetched) */
static void
pin_ask_show(
	PinAsk *a
){
	GListModel *items = lattice_pinned_messages_get_items(a->pins);
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	guint i;

	if (a->changed_id != 0)
		g_clear_signal_handler(&a->changed_id, a->pins);
	g_clear_handle_id(&a->timeout_id, g_source_remove);
	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i);

		g_ptr_array_add(choices, pin_candidate(a->self, item));
	}
	if (choices->len == 0)
	{
		say(a->self, "No pinned messages in this room");
		pin_ask_free(a);
		return;
	}
	lattice_minibuffer_read(a->self->minibuffer, a->what == PIN_UNPIN ? "Unpin:" : "Pinned message:", NULL, choices,
	                        NULL, NULL, NULL, TRUE, on_pin_chosen, a, pin_ask_free);
}

static void
on_pins_changed(
	LatticePinnedMessages *pins,
	gpointer               user_data
){
	if (!lattice_pinned_messages_get_loading(pins))
		pin_ask_show(user_data);
}

static gboolean
on_pins_timeout(
	gpointer user_data
){
	PinAsk *a = user_data;

	a->timeout_id = 0;
	pin_ask_show(a);  /* what has arrived (5 s) */
	return G_SOURCE_REMOVE;
}

static gboolean
can_pin_here(
	LatticeCommands *self
){
	LatticeRoom *room = lattice_app_get_room(self->app, self->room_id);

	if (room == NULL || !lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN))
	{
		say(self, "You cannot pin messages in this room");
		return FALSE;
	}
	return TRUE;
}

/* M-x pinned-messages / unpin-message: the room's pins, newest first
 * (far ones fetched first, 5 s at most) */
static void
pins_ask(
	LatticeCommands *self,
	PinWhat          what
){
	PinAsk *a;

	if (current_room(self, what == PIN_UNPIN ? "unpin a message" : "see its pinned messages") == NULL)
		return;
	if (what == PIN_UNPIN && !can_pin_here(self))
		return;
	a = g_new0(PinAsk, 1);
	a->self = g_object_ref(self);
	a->room_id = g_strdup(self->room_id);
	a->what = what;
	a->pins = lattice_pinned_messages_new(self->app, self->room_id);
	if (!lattice_pinned_messages_get_loading(a->pins))
	{
		pin_ask_show(a);
		return;
	}
	say(self, "Fetching the pinned messages\xe2\x80\xa6");
	a->changed_id = g_signal_connect(a->pins, "changed", G_CALLBACK(on_pins_changed), a);
	a->timeout_id = g_timeout_add_seconds(5, on_pins_timeout, a);
}

static void
cmd_pinned_messages(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	pins_ask(self, PIN_SHOW);
}

static void
cmd_unpin_message(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	pins_ask(self, PIN_UNPIN);
}

/* M-x pin-message: one of the room's recent messages, newest first */
static void
cmd_pin_message(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	GListModel *timeline;
	PinAsk *a;
	guint n;
	guint i;

	(void)argument;
	(void)user_data;
	if (current_room(self, "pin a message") == NULL || !can_pin_here(self))
		return;
	timeline = G_LIST_MODEL(lattice_app_get_timeline(self->app, self->room_id));
	n = timeline != NULL ? g_list_model_get_n_items(timeline) : 0;
	for (i = n; i > 0 && choices->len < 50; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, i - 1);
		const gchar *id = lattice_timeline_item_get_event_id(item);
		LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

		if (lattice_timeline_item_is_virtual(item) || id == NULL || id[0] != '$' || g_str_has_prefix(id, "$local.") ||
		    kind == LATTICE_TIMELINE_ITEM_KIND_STATE || kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			continue;
		g_ptr_array_add(choices, pin_candidate(self, item));
	}
	if (choices->len == 0)
	{
		say(self, "No messages to pin (loaded so far)");
		return;
	}
	a = g_new0(PinAsk, 1);
	a->self = g_object_ref(self);
	a->room_id = g_strdup(self->room_id);
	a->what = PIN_PIN;
	lattice_minibuffer_read(self->minibuffer, "Pin:", NULL, choices, NULL, NULL, NULL, TRUE, on_pin_chosen, a,
	                        pin_ask_free);
}

static void
cmd_reply_last(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeChatController *controller;
	GListModel *list;
	guint n;

	(void)argument;
	(void)user_data;
	if (current_room(self, "reply") == NULL)
		return;
	controller = lattice_app_get_chat_controller(self->app, self->room_id);
	list = G_LIST_MODEL(lattice_app_get_timeline(self->app, self->room_id));
	for (n = (controller != NULL && list != NULL) ? g_list_model_get_n_items(list) : 0; n > 0; n--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(list, n - 1);

		if (!lattice_timeline_item_get_is_own(item) && lattice_chat_controller_can_reply(controller, item))
		{
			lattice_chat_controller_set_reply_to(controller, lattice_timeline_item_get_event_id(item));
			g_signal_emit(self, signals[SIGNAL_FOCUS_COMPOSER], 0);
			return;
		}
	}
	say(self, "Nothing to reply to");
}

static void
cmd_edit_last(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeChatController *controller;
	g_autofree gchar *text = NULL;

	(void)argument;
	(void)user_data;
	if (current_room(self, "edit a message") == NULL)
		return;
	controller = lattice_app_get_chat_controller(self->app, self->room_id);
	if (controller == NULL || !lattice_chat_controller_start_edit_last(controller, &text))
	{
		say(self, "No message of yours to edit");
		return;
	}
	g_signal_emit(self, signals[SIGNAL_COMPOSER_TEXT], 0, text != NULL ? text : "");
}

static void
cmd_keyboard_quit(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	lattice_keymap_reset(self->keymap);
	/* a running AI request stops too */
	if (lattice_commands_ai_cancel_internal(self))
		say(self, "Stopped the AI request");
	else
		say(self, "Quit");
}

/* ── stickers ────────────────────────────────────────────────────────── */

/* The most stickers the prompt offers. */
#define STICKER_MAX (2000)

/* An open sticker prompt, or a sticker waiting for a yes. */
typedef struct
{
	LatticeCommands     *self;       /* ref */
	gchar               *room_id;
	GPtrArray           *offered;    /* LatticeSticker*: a candidate's value is its index */
	LatticeStickerStore *store;      /* ref, while the local packs load */
	gulong               loaded_id;
	gchar               *sessions;   /* the unverified ones a "send anyway" names */
} StickerAsk;

static void
sticker_ask_free(
	gpointer p
){
	StickerAsk *a = p;

	if (a->loaded_id != 0)
		g_signal_handler_disconnect(a->store, a->loaded_id);
	g_clear_object(&a->store);
	g_ptr_array_unref(a->offered);
	g_free(a->sessions);
	g_free(a->room_id);
	g_object_unref(a->self);
	g_free(a);
}

static StickerAsk *
sticker_ask_new(
	LatticeCommands *self,
	const gchar     *room_id
){
	StickerAsk *a = g_new0(StickerAsk, 1);

	a->self = g_object_ref(self);
	a->room_id = g_strdup(room_id);
	a->offered = g_ptr_array_new_with_free_func(g_object_unref);
	return a;
}

/* @text on one line: a pack's words are a stranger's. */
static gchar *
sticker_words(
	const gchar *text
){
	GString *out = g_string_new(NULL);
	const gchar *p;

	for (p = text != NULL ? text : ""; *p != '\0'; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		g_string_append_unichar(out, g_unichar_isprint(c) ? c : ' ');
	}
	g_strstrip(out->str);
	return g_string_free(out, FALSE);
}

/*
 * sticker_complete:
 *
 * The prompt's completer: every sticker of the room's packs in the order
 * the picker has them, by shortcode, with its description and pack as the
 * detail (matched too) and its image.
 */
static GPtrArray *
sticker_complete(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	StickerAsk *a = user_data;
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autoptr(GListModel) packs = NULL;
	guint i;

	(void)input;
	(void)query;
	g_ptr_array_set_size(a->offered, 0);
	if (a->self->app == NULL)
		return out;
	packs = lattice_app_get_sticker_packs(a->self->app, a->room_id, LATTICE_STICKER_USAGE_STICKER);
	for (i = 0; i < g_list_model_get_n_items(packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(packs, i);
		g_autofree gchar *pack_name = sticker_words(lattice_sticker_pack_get_display_name(pack));
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);
		guint j;

		for (j = 0; j < g_list_model_get_n_items(stickers) && out->len < STICKER_MAX; j++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, j);
			g_autofree gchar *body = sticker_words(lattice_sticker_get_body(sticker));
			g_autofree gchar *detail = NULL;
			g_autofree gchar *value = NULL;
			LatticeCandidate *c;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_STICKER) == 0)
				continue;
			/* the description, unless it only repeats the shortcode */
			detail = (*body == '\0' || strcmp(body, lattice_sticker_get_shortcode(sticker)) == 0)
			         ? g_strdup(pack_name) : g_strdup_printf("%s \xc2\xb7 %s", body, pack_name);
			value = g_strdup_printf("%u", a->offered->len);
			c = lattice_candidate_new(LATTICE_CANDIDATE_STICKER, lattice_sticker_get_shortcode(sticker), detail,
			                          value);
			lattice_candidate_set_image(c, lattice_sticker_get_path(sticker) != NULL
			                               ? lattice_sticker_get_path(sticker) : lattice_sticker_get_url(sticker));
			g_ptr_array_add(out, c);
			g_ptr_array_add(a->offered, g_steal_pointer(&sticker));
		}
	}
	return out;
}

static void sticker_confirmed(gpointer data);

/* Sends @sticker to @room_id; unverified sessions there ask first. */
static void
sticker_send(
	LatticeCommands *self,
	const gchar     *room_id,
	LatticeSticker  *sticker
){
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;

	controller = self->app != NULL ? lattice_app_get_chat_controller(self->app, room_id) : NULL;
	if (controller == NULL)
	{
		say(self, "This room cannot be written to");
		return;
	}
	if (lattice_chat_controller_send_sticker(controller, sticker, &error))
		return;
	if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		StickerAsk *next = sticker_ask_new(self, room_id);
		g_autofree gchar *question = g_strdup_printf("%s. Send anyway?", error->message);

		g_ptr_array_add(next->offered, g_object_ref(sticker));
		next->sessions = g_strdup(lattice_chat_controller_get_unverified_key(controller));
		ask_yes_no(self, question, sticker_confirmed, next, sticker_ask_free);
		return;
	}
	say(self, error->message);
}

static void
sticker_confirmed(
	gpointer data
){
	StickerAsk *a = data;
	LatticeChatController *controller;

	controller = a->self->app != NULL ? lattice_app_get_chat_controller(a->self->app, a->room_id) : NULL;
	if (controller == NULL)
		return;
	(void)lattice_chat_controller_accept_unverified_seen(controller, a->sessions);
	sticker_send(a->self, a->room_id, g_ptr_array_index(a->offered, 0));
}

static void
on_sticker_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	StickerAsk *a = user_data;
	guint64 index;

	if (value == NULL || candidate == NULL ||
	    !g_ascii_string_to_unsigned(value, 10, 0, G_MAXUINT, &index, NULL) || index >= a->offered->len)
		return;
	sticker_send(a->self, a->room_id, g_ptr_array_index(a->offered, (guint)index));
}

/* The local packs are in: the open prompt lists them. */
static void
on_sticker_packs_loaded(
	LatticeStickerStore *store,
	gpointer             user_data
){
	StickerAsk *a = user_data;
	LatticeMinibuffer *mb = a->self->minibuffer;

	g_signal_handler_disconnect(store, a->loaded_id);
	a->loaded_id = 0;
	lattice_minibuffer_refresh(mb);
	lattice_minibuffer_set_note(mb, a->offered->len == 0 ? "No sticker packs (import one, or enable a room's)" : NULL);
}

/*
 * cmd_sticker_picker:
 *
 * M-x sticker-picker (C-c i s, SPC i s): the room's stickers in the
 * minibuffer, narrowed as you type; RET sends the selected one.  What
 * follows the name is typed already.  The local packs load off the main
 * loop: until they are in, the prompt says so.
 */
static void
cmd_sticker_picker(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeStickerStore *store;
	StickerAsk *a;
	g_autoptr(GListModel) packs = NULL;

	(void)user_data;
	if (current_room(self, "send a sticker") == NULL)
		return;
	/* asking for the packs starts loading the local ones */
	packs = lattice_app_get_sticker_packs(self->app, self->room_id, LATTICE_STICKER_USAGE_STICKER);
	store = lattice_app_get_stickers(self->app);
	if (g_list_model_get_n_items(packs) == 0 && lattice_sticker_store_is_loaded(store))
	{
		say(self, "No sticker packs (import one, or enable a room's)");
		return;
	}
	a = sticker_ask_new(self, self->room_id);
	if (!lattice_sticker_store_is_loaded(store))
	{
		a->store = g_object_ref(store);
		a->loaded_id = g_signal_connect(store, "loaded", G_CALLBACK(on_sticker_packs_loaded), a);
	}
	/* the completer and the answer share @a, freed with the answer (as in
	 * search_prompt()) */
	lattice_minibuffer_read(self->minibuffer, "Sticker:", argument, NULL, sticker_complete, a, NULL, TRUE,
	                        on_sticker_chosen, a, sticker_ask_free);
	if (a->loaded_id != 0)
		lattice_minibuffer_set_note(self->minibuffer, "Loading sticker packs\xe2\x80\xa6");
}

/* ── custom emoji: add, remove, share, clean up ──────────────────────── */

typedef struct
{
	LatticeCommands *self;       /* ref */
	LatticeAccount  *account;    /* ref: whose emoji, whichever is shown when it ends */
	gchar           *room_id;    /* the room open when it was asked, or NULL */
	gchar           *path;
	gchar           *shortcode;
	GListModel      *packs;      /* remove-emoji: a value is "pack:shortcode" */
	gchar          **names;      /* share-emoji, clean-up-emoji: which */
} EmojiAsk;

static void
emoji_ask_free(
	gpointer data
){
	EmojiAsk *a = data;

	g_object_unref(a->self);
	g_object_unref(a->account);
	g_free(a->room_id);
	g_free(a->path);
	g_free(a->shortcode);
	g_clear_object(&a->packs);
	g_strfreev(a->names);
	g_free(a);
}

/* A signed-in account's question, or NULL with a message. */
static EmojiAsk *
emoji_ask_new(
	LatticeCommands *self
){
	LatticeAccount *account = self->app != NULL ? lattice_app_get_active_account(self->app) : NULL;
	EmojiAsk *a;

	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		say(self, "Custom emoji need a signed-in account");
		return NULL;
	}
	a = g_new0(EmojiAsk, 1);
	a->self = g_object_ref(self);
	a->account = g_object_ref(account);
	a->room_id = g_strdup(self->room_id);
	return a;
}

/* The next question of the same matter: a prompt frees its own. */
static EmojiAsk *
emoji_ask_copy(
	EmojiAsk    *from,
	const gchar *path,
	const gchar *shortcode
){
	EmojiAsk *a = g_new0(EmojiAsk, 1);

	a->self = g_object_ref(from->self);
	a->account = g_object_ref(from->account);
	a->room_id = g_strdup(from->room_id);
	a->path = g_strdup(path);
	a->shortcode = g_strdup(shortcode);
	return a;
}

static void
on_emoji_added(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	EmojiAsk *a = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		/* a room they may not change is left out before it is asked */
		g_autofree gchar *text = g_strdup_printf(a->room_id != NULL ? "Added :%s: for everyone in this room"
		                                                            : "Added :%s: for you alone", a->shortcode);

		say(a->self, text);
	}
	else
		say(a->self, error->message);
	emoji_ask_free(a);
}

static void
on_emoji_named(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	EmojiAsk *a = user_data;
	EmojiAsk *next;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *name = NULL;
	gsize len;

	(void)candidate;
	if (value == NULL)
		return;
	/* ":name:" is how it will be written */
	name = g_strstrip(g_strdup(value));
	len = strlen(name);
	if (len > 2 && name[0] == ':' && name[len - 1] == ':')
	{
		name[len - 1] = '\0';
		memmove(name, name + 1, len - 1);
	}
	if (!lattice_sticker_validate_shortcode(name, &error))
	{
		say(a->self, error->message);
		return;
	}
	/* everyone in the room gets it, where the user may give it to them */
	next = emoji_ask_copy(a, a->path, name);
	if (next->room_id != NULL && !lattice_account_can_publish_room_pack(a->account, next->room_id))
		g_clear_pointer(&next->room_id, g_free);
	say(a->self, "Adding the emoji\xe2\x80\xa6");
	lattice_account_add_emoji_async(a->account, next->room_id, name, a->path, NULL, on_emoji_added, next);
}

static void
on_emoji_picture(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	EmojiAsk *a = user_data;
	g_autofree gchar *path = NULL;
	g_autofree gchar *name = NULL;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	path = expand_home(value);
	name = lattice_sticker_suggest_shortcode(path);
	lattice_minibuffer_read(a->self->minibuffer, "Emoji name:", name, NULL, NULL, NULL, NULL, FALSE, on_emoji_named,
	                        emoji_ask_copy(a, path, NULL), emoji_ask_free);
}

/* add-emoji: the picture and the name (from the file's); for everyone in
 * the room where the user may change its emoji */
static void
cmd_add_emoji(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	EmojiAsk *a = emoji_ask_new(self);

	(void)user_data;
	if (a == NULL)
		return;
	lattice_minibuffer_read(self->minibuffer, "Picture for the emoji:", argument != NULL ? argument : "~/", NULL,
	                        lattice_minibuffer_complete_files_async,
	                        lattice_minibuffer_file_completion_new(self->minibuffer),
	                        lattice_minibuffer_file_completion_free, FALSE, on_emoji_picture, a, emoji_ask_free);
}

static void
on_emoji_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCommands) self = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error))
		say(self, "Emoji removed");
	else
		say(self, error->message);
}

static void
on_emoji_to_remove(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	EmojiAsk *a = user_data;
	g_autoptr(LatticeStickerPack) pack = NULL;
	const gchar *colon = value != NULL ? strchr(value, ':') : NULL;

	(void)candidate;
	if (colon == NULL)
		return;
	pack = g_list_model_get_item(a->packs, (guint)g_ascii_strtoull(value, NULL, 10));
	if (pack != NULL)
		lattice_account_remove_emoji_async(a->account, lattice_sticker_pack_get_room_id(pack),
		                                   lattice_sticker_pack_get_state_key(pack), colon + 1, NULL, on_emoji_removed,
		                                   g_object_ref(a->self));
}

static void
cmd_remove_emoji(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	EmojiAsk *a = emoji_ask_new(self);
	g_autoptr(GPtrArray) choices = NULL;
	guint i;
	guint k;

	(void)user_data;
	if (a == NULL)
		return;
	/* the packs as they are now: the account's list changes under a prompt */
	a->packs = lattice_account_list_own_emoji(a->account, a->room_id);
	choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	for (i = 0; i < g_list_model_get_n_items(a->packs); i++)
	{
		g_autoptr(LatticeStickerPack) pack = g_list_model_get_item(a->packs, i);
		GListModel *stickers = lattice_sticker_pack_get_stickers(pack);

		for (k = 0; k < g_list_model_get_n_items(stickers); k++)
		{
			g_autoptr(LatticeSticker) sticker = g_list_model_get_item(stickers, k);
			g_autofree gchar *label = NULL;
			g_autofree gchar *value = NULL;

			if ((lattice_sticker_pack_get_sticker_usage(pack, sticker) & LATTICE_STICKER_USAGE_EMOTICON) == 0)
				continue;
			label = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker));
			value = g_strdup_printf("%u:%s", i, lattice_sticker_get_shortcode(sticker));
			g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, label,
			                                               lattice_sticker_pack_get_room_id(pack) != NULL
			                                               ? "for everyone in this room" : "yours", value));
		}
	}
	if (choices->len == 0)
	{
		say(self, "No custom emoji of yours here");
		emoji_ask_free(a);
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Remove emoji:", argument, choices, NULL, NULL, NULL, TRUE,
	                        on_emoji_to_remove, a, emoji_ask_free);
}

/* The question of a command that changes the room's emoji, or NULL with a
 * message. */
static EmojiAsk *
emoji_ask_room(
	LatticeCommands *self
){
	EmojiAsk *a = emoji_ask_new(self);

	if (a == NULL)
		return NULL;
	if (a->room_id != NULL && lattice_account_can_publish_room_pack(a->account, a->room_id))
		return a;
	say(self, a->room_id == NULL ? "Open a room first" : "You are not allowed to change this room's emoji");
	emoji_ask_free(a);
	return NULL;
}

static void
on_emoji_shared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCommands) self = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error))
		say(self, "Everyone in the room can use your emoji now");
	else
		say(self, error->message);
}

static void
share_emoji(
	gpointer data
){
	EmojiAsk *a = data;

	say(a->self, "Sharing the emoji\xe2\x80\xa6");
	lattice_account_share_emoji_async(a->account, a->room_id, (const gchar * const *)a->names, NULL, on_emoji_shared,
	                                  g_object_ref(a->self));
}

static void
cmd_share_emoji(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	EmojiAsk *a = emoji_ask_room(self);
	g_autofree gchar *question = NULL;

	(void)argument;
	(void)user_data;
	if (a == NULL)
		return;
	a->names = lattice_account_list_emoji_to_share(a->account, a->room_id);
	if (a->names[0] == NULL)
	{
		say(self, "This room has all of your emoji");
		emoji_ask_free(a);
		return;
	}
	question = g_strdup_printf("Share %u of your emoji with everyone in this room?", g_strv_length(a->names));
	ask_yes_no(self, question, share_emoji, a, emoji_ask_free);
}

static void
on_emoji_cleaned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCommands) self = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_account_change_emoji_finish(LATTICE_ACCOUNT(source), result, &error))
		say(self, "Your copies are removed; the room's emoji work in all your rooms");
	else
		say(self, error->message);
}

static void
clean_up_emoji(
	gpointer data
){
	EmojiAsk *a = data;

	say(a->self, "Removing your copies\xe2\x80\xa6");
	lattice_account_remove_doubled_emoji_async(a->account, a->room_id, (const gchar * const *)a->names, NULL,
	                                           on_emoji_cleaned, g_object_ref(a->self));
}

static void
on_emoji_compared(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	EmojiAsk *a = user_data;
	g_auto(GStrv) different = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	guint n_different;

	if (!lattice_account_compare_emoji_finish(LATTICE_ACCOUNT(source), result, &a->names, &different, &error))
	{
		say(a->self, error->message);
		emoji_ask_free(a);
		return;
	}
	n_different = g_strv_length(different);
	if (a->names[0] == NULL)
	{
		text = n_different == 0 ? g_strdup("No emoji is both yours and this room's")
		                        : g_strdup_printf("%u names are both yours and this room's, but not the same picture",
		                                          n_different);
		say(a->self, text);
		emoji_ask_free(a);
		return;
	}
	text = g_strdup_printf("Remove your copies of %u emoji this room has, too (another picture, kept: %u)?",
	                       g_strv_length(a->names), n_different);
	ask_yes_no(a->self, text, clean_up_emoji, a, emoji_ask_free);
}

static void
cmd_clean_up_emoji(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	EmojiAsk *a = emoji_ask_room(self);

	(void)argument;
	(void)user_data;
	if (a == NULL)
		return;
	say(self, "Comparing the pictures\xe2\x80\xa6");
	lattice_account_compare_emoji_async(a->account, a->room_id, NULL, on_emoji_compared, a);
}

/* ── message actions ─────────────────────────────────────────────────── */

/*
 * M-x message-actions: a message (one of the room's recent ones, newest
 * first, or the event id given as the argument), then what to do with
 * it: what GTK's message toolbar and menu offer, for any frontend.  The
 * message is looked up again at every step (it may have been edited or
 * removed while a prompt was open).  What only a frontend can do (the
 * clipboard, a text to read, a thread pane) goes out as ::copy-text,
 * ::show-text and ::open-thread.
 */

typedef struct
{
	LatticeCommands *self;      /* ref */
	gchar           *room_id;
	gchar           *event_id;
	gchar           *extra;     /* the reason (remove), the room (forward) */
} MsgAsk;

static MsgAsk *
msg_ask_new(
	LatticeCommands *self,
	const gchar     *room_id,
	const gchar     *event_id,
	const gchar     *extra
){
	MsgAsk *a = g_new0(MsgAsk, 1);

	a->self = g_object_ref(self);
	a->room_id = g_strdup(room_id);
	a->event_id = g_strdup(event_id);
	a->extra = g_strdup(extra);
	return a;
}

static void
msg_ask_free(
	gpointer data
){
	MsgAsk *a = data;

	g_object_unref(a->self);
	g_free(a->room_id);
	g_free(a->event_id);
	g_free(a->extra);
	g_free(a);
}

/* a reply in one of the room's threads (a thread view shows it, the
 * room's timeline only summarizes it) */
static LatticeTimelineItem *
thread_item(
	LatticeApp  *app,
	const gchar *room_id,
	const gchar *event_id
){
	GListModel *threads = lattice_app_get_threads(app, room_id);
	guint i;

	for (i = 0; threads != NULL && i < g_list_model_get_n_items(threads); i++)
	{
		g_autoptr(LatticeThread) thread = g_list_model_get_item(threads, i);
		LatticeTimelineModel *timeline = lattice_app_get_thread_timeline(app, room_id,
		                                                                 lattice_thread_get_root_id(thread));
		LatticeTimelineItem *item = timeline != NULL ? lattice_timeline_model_lookup(timeline, event_id, NULL)
		                                             : NULL;

		if (item != NULL)
			return item;
	}
	return NULL;
}

/* the message now (in the room, or in one of its threads), or NULL
 * with a message */
static LatticeTimelineItem *
msg_item(
	const MsgAsk *a
){
	LatticeTimelineModel *timeline = a->self->app != NULL ? lattice_app_get_timeline(a->self->app, a->room_id)
	                                                      : NULL;
	LatticeTimelineItem *item = timeline != NULL ? lattice_timeline_model_lookup(timeline, a->event_id, NULL)
	                                             : NULL;

	if (item == NULL && a->self->app != NULL && a->event_id != NULL)
		item = thread_item(a->self->app, a->room_id, a->event_id);

	if (item == NULL || lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
	{
		say(a->self, "That message is gone");
		return NULL;
	}
	return item;
}

/* a message from the server (not a local echo, not a day divider) */
static gboolean
msg_is_sent(
	LatticeTimelineItem *item
){
	const gchar *id = lattice_timeline_item_get_event_id(item);

	return !lattice_timeline_item_is_virtual(item) && id != NULL && id[0] == '$' && !g_str_has_prefix(id, "$local.");
}

/* the room's last @max messages a person can act on, newest first */
static GPtrArray *
recent_message_choices(
	LatticeCommands *self,
	guint            max
){
	GPtrArray *choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	GListModel *timeline = G_LIST_MODEL(lattice_app_get_timeline(self->app, self->room_id));
	guint n = timeline != NULL ? g_list_model_get_n_items(timeline) : 0;
	guint i;

	for (i = n; i > 0 && choices->len < max; i--)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(timeline, i - 1);
		LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);

		if (!msg_is_sent(item) || kind == LATTICE_TIMELINE_ITEM_KIND_STATE ||
		    kind == LATTICE_TIMELINE_ITEM_KIND_REDACTED)
			continue;
		g_ptr_array_add(choices, pin_candidate(self, item));
	}
	return choices;
}

static void
add_action(
	GPtrArray   *choices,
	const gchar *label,
	const gchar *detail,
	const gchar *value
){
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, label, detail, value));
}

/*
 * message_action_choices:
 *
 * What can be done with @item here, in the order of GTK's menu: only
 * what the room and the message allow (an edit only of your own message,
 * a pin only with the power to, a removal only of what you may remove).
 */
static GPtrArray *
message_action_choices(
	LatticeCommands     *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	GPtrArray *choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	LatticeChatController *c = lattice_app_get_chat_controller(self->app, room_id);
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);
	gboolean sent = msg_is_sent(item);

	/* an undecryptable message: try again, and ask the key backup again */
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
		add_action(choices, "Retry decryption", "with the keys held now, and ask your key backup again", "retry-decrypt");
	if (c != NULL && sent)
		add_action(choices, "React\xe2\x80\xa6", "add or take back a reaction", "react");
	if (c != NULL && lattice_chat_controller_can_reply(c, item))
	{
		add_action(choices, "Reply", "quote it in your next message", "reply");
		add_action(choices, "Reply in thread", "open its thread", "thread");
	}
	if (c != NULL && lattice_chat_controller_can_edit(c, item))
		add_action(choices, "Edit", "change your message", "edit");
	if (sent && room != NULL && lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN))
	{
		if (lattice_room_is_pinned(room, lattice_timeline_item_get_event_id(item)))
			add_action(choices, "Unpin", "take it off the pinned messages", "unpin");
		else
			add_action(choices, "Pin", "show it at the top of the room", "pin");
	}
	if (c != NULL && lattice_chat_controller_can_forward(c, item))
		add_action(choices, "Forward\xe2\x80\xa6", "send it to another room", "forward");
	if (sent)
		add_action(choices, "Share\xe2\x80\xa6", "a link to it (and its QR code)", "share");
	if (sent && lattice_timeline_item_get_media_mxc(item) != NULL)
		add_action(choices, "Save\xe2\x80\xa6", "the file, to a place you name", "save");
	add_action(choices, "Copy text", "as plain text", "copy-plain");
	add_action(choices, "Copy as Markdown", "the formatting as Markdown", "copy-markdown");
	add_action(choices, "Copy as org", "the formatting as org-mode", "copy-org");
	if (sent)
		add_action(choices, "Copy link", "a matrix.to link to it", "copy-link");
	add_action(choices, "View source", "what lattice holds for it", "source");
	if (sent && !lattice_timeline_item_get_is_own(item))
		add_action(choices, "Report\xe2\x80\xa6", "to your server's admins", "report");
	if (c != NULL && lattice_chat_controller_can_redact(c, item))
		add_action(choices, "Remove\xe2\x80\xa6", "for everyone, with a reason", "remove");
	/* the AI actions this room allows (none without AI or with it off) */
	if (sent)
		lattice_commands_ai_add_actions_internal(self, room_id, item, choices);
	return choices;
}

/**
 * lattice_commands_message_actions:
 * @self: a #LatticeCommands
 * @room_id: the room @item is in
 * @item: a message
 *
 * What can be done with @item, for a menu: what the room and the message
 * allow, in the order to show it.  A candidate's value is the action;
 * "message-actions EVENT-ID ACTION" (lattice_commands_run()) does it.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the actions
 */
GPtrArray *
lattice_commands_message_actions(
	LatticeCommands     *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), NULL);
	g_return_val_if_fail(room_id != NULL, NULL);
	g_return_val_if_fail(LATTICE_IS_TIMELINE_ITEM(item), NULL);
	if (self->app == NULL || lattice_timeline_item_is_virtual(item))
		return g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	return message_action_choices(self, room_id, item);
}

/* the link to the message, with routing servers (the sender's, yours) */
static gchar *
msg_link(
	const MsgAsk        *a,
	LatticeTimelineItem *item
){
	const gchar *users[3] = { NULL, NULL, NULL };

	users[0] = lattice_timeline_item_get_sender_id(item);
	users[1] = lattice_app_get_own_user_id(a->self->app);
	return lattice_permalink_for_event(a->room_id, a->event_id, (const gchar * const *)users);
}

static void
msg_copy(
	const MsgAsk *a,
	const gchar  *text,
	const gchar  *what
){
	if (text == NULL || *text == '\0')
	{
		say(a->self, "Nothing to copy");
		return;
	}
	g_signal_emit(a->self, signals[SIGNAL_COPY_TEXT], 0, text);
	say(a->self, what);
}

/* ── react ── */

static void
on_react_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;
	LatticeChatController *c;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *emoji = NULL;

	(void)candidate;
	if (value == NULL || msg_item(a) == NULL || (c = lattice_app_get_chat_controller(a->self->app, a->room_id)) == NULL)
		return;
	key = g_strstrip(g_strdup(value));
	if (*key == '\0' || strlen(key) > 512 || strchr(key, ' ') != NULL)
	{
		say(a->self, "One emoji, or a :shortcode:");
		return;
	}
	emoji = lattice_chat_controller_find_reaction_key(c, key);
	if (emoji == NULL)
	{
		g_autofree gchar *text = g_strdup_printf("No emoji called %s", key);

		say(a->self, text);
		return;
	}
	if (!lattice_chat_controller_toggle_reaction(c, a->event_id, emoji, &error))
	{
		say(a->self, error != NULL ? error->message : "Could not react here");
		return;
	}
	{
		g_autofree gchar *name = lattice_chat_controller_describe_reaction(c, emoji);
		g_autofree gchar *text = g_strdup_printf("Reacted with %s", name);

		say(a->self, text);
	}
}

static void
ask_react(
	const MsgAsk *a
){
	static const gchar *const quick[][2] = {
		{ "\xf0\x9f\x91\x8d", "thumbs up" },     { "\xe2\x9d\xa4\xef\xb8\x8f", "heart" },
		{ "\xf0\x9f\x98\x82", "laughing" },      { "\xf0\x9f\x8e\x89", "party" },
		{ "\xf0\x9f\x98\xae", "surprised" },     { "\xf0\x9f\x98\xa2", "sad" },
		{ "\xf0\x9f\x99\x8f", "thanks" },        { "\xf0\x9f\x91\x80", "looking" },
		{ "\xe2\x9c\x85", "done" },              { "\xf0\x9f\x9a\x80", "ship it" },
	};
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autoptr(GListModel) packs = NULL;
	g_autoptr(GListModel) custom = NULL;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(quick); i++)
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, quick[i][0], quick[i][1], quick[i][0]));
	/* the room's custom emoji, by name */
	packs = lattice_app_get_sticker_packs(a->self->app, a->room_id, LATTICE_STICKER_USAGE_EMOTICON);
	if (packs != NULL)
		custom = lattice_sticker_packs_search(packs, "", LATTICE_STICKER_USAGE_EMOTICON, 500);
	for (i = 0; custom != NULL && i < g_list_model_get_n_items(custom); i++)
	{
		g_autoptr(LatticeSticker) sticker = g_list_model_get_item(custom, i);
		g_autofree gchar *code = g_strdup_printf(":%s:", lattice_sticker_get_shortcode(sticker));

		if (lattice_sticker_get_url(sticker) != NULL)
			g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, code, "custom emoji", code));
	}
	lattice_minibuffer_read(a->self->minibuffer, "React with (an emoji or :shortcode:):", NULL, choices, NULL, NULL,
	                        NULL, FALSE, on_react_chosen, msg_ask_new(a->self, a->room_id, a->event_id, NULL),
	                        msg_ask_free);
}

/* ── forward ── */

static void forward_to(MsgAsk *a, gboolean confirmed);

static void
forward_confirmed(
	gpointer data
){
	forward_to(data, TRUE);
}

typedef struct
{
	MsgAsk *ask;
	gchar  *sessions;   /* the ones the question named */
} ForwardAsk;

static void
forward_ask_free(
	gpointer data
){
	ForwardAsk *f = data;

	msg_ask_free(f->ask);
	g_free(f->sessions);
	g_free(f);
}

/* "Send anyway": the unverified sessions of the room it goes to are
 * accepted, while they are the ones that were asked about; with others the
 * forward asks again. */
static void
forward_accepted(
	gpointer data
){
	ForwardAsk *f = data;
	LatticeChatController *target = lattice_app_get_chat_controller(f->ask->self->app, f->ask->extra);

	if (target != NULL)
		(void)lattice_chat_controller_accept_unverified_seen(target, f->sessions);
	forward_to(f->ask, FALSE);
}

static void
forward_to(
	MsgAsk   *a,
	gboolean  confirmed
){
	LatticeChatController *target = lattice_app_get_chat_controller(a->self->app, a->extra);
	LatticeTimelineItem *item = msg_item(a);
	g_autoptr(GError) error = NULL;

	if (item == NULL)
		return;
	if (target == NULL)
	{
		say(a->self, "That room cannot be written to");
		return;
	}
	if (!lattice_chat_controller_forward(target, item, a->room_id, confirmed, &error))
	{
		/* two questions share the error; only an encrypted room asks
		 * about its sessions */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) &&
		    lattice_chat_controller_get_encrypted(target))
		{
			ForwardAsk *f = g_new0(ForwardAsk, 1);

			f->ask = msg_ask_new(a->self, a->room_id, a->event_id, a->extra);
			f->sessions = g_strdup(lattice_chat_controller_get_unverified_key(target));
			ask_yes_no(a->self, error->message, forward_accepted, f, forward_ask_free);
			return;
		}
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			ask_yes_no(a->self, "Forward an encrypted message into a room that is not encrypted?",
			           forward_confirmed, msg_ask_new(a->self, a->room_id, a->event_id, a->extra), msg_ask_free);
			return;
		}
		say(a->self, error->message);
		return;
	}
	say(a->self, "Forwarded");
}

static void
on_forward_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	g_free(a->extra);
	a->extra = g_strdup(value);
	forward_to(a, FALSE);
}

/* ── remove and report ── */

static void
remove_confirmed(
	gpointer data
){
	MsgAsk *a = data;
	LatticeChatController *c = lattice_app_get_chat_controller(a->self->app, a->room_id);
	g_autoptr(GError) error = NULL;

	if (msg_item(a) == NULL)
		return;
	if (c == NULL || !lattice_chat_controller_redact(c, a->event_id, a->extra != NULL && *a->extra != '\0'
	                                                                 ? a->extra : NULL, &error))
	{
		say(a->self, error != NULL ? error->message : "Could not remove it");
		return;
	}
	say(a->self, "Removed");
}

static void
on_remove_reason(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;
	g_autofree gchar *reason = NULL;

	(void)candidate;
	if (value == NULL)
		return;
	reason = g_strstrip(g_strdup(value));
	ask_yes_no(a->self, "Remove this message for everyone?", remove_confirmed,
	           msg_ask_new(a->self, a->room_id, a->event_id, reason), msg_ask_free);
}

static void
on_reported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeCommands *self = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		say(self, "Reported to your server's admins");
	else
	{
		g_autofree gchar *text = g_strdup_printf("Could not report it: %s", error->message);

		say(self, text);
	}
	g_object_unref(self);
}

static void
on_report_reason(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;
	LatticeRoom *room;
	g_autofree gchar *reason = NULL;

	(void)candidate;
	if (value == NULL || msg_item(a) == NULL)
		return;
	room = lattice_app_get_room(a->self->app, a->room_id);
	if (room == NULL)
		return;
	reason = g_strstrip(g_strdup(value));
	lattice_room_report_event_async(room, a->event_id, *reason != '\0' ? reason : NULL, NULL, on_reported,
	                                g_object_ref(a->self));
}

/* ── share ── */

/* the link, and its QR code as text (when lattice was built with one) */
static gchar *
share_text(
	const gchar *link
){
	GString *text = g_string_new(link);
	g_autoptr(GBytes) payload = g_bytes_new(link, strlen(link));
	g_autoptr(GBytes) modules = NULL;
	guint width = 0;

	if (lattice_qr_is_supported() && (modules = lattice_qr_encode(payload, &width, NULL)) != NULL)
	{
		gchar **lines = lattice_qr_login_render_text(modules, width);
		guint i;

		g_string_append(text, "\n\n");
		for (i = 0; lines != NULL && lines[i] != NULL; i++)
		{
			g_string_append(text, lines[i]);
			g_string_append_c(text, '\n');
		}
		lattice_qr_login_free_text(lines);
	}
	return g_string_free(text, FALSE);
}

/* ── the action ── */

static void
on_message_action(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;
	LatticeTimelineItem *item;
	LatticeChatController *c;

	(void)candidate;
	if (value == NULL || *value == '\0' || a->self->app == NULL || (item = msg_item(a)) == NULL)
		return;
	if (lattice_commands_ai_run_action_internal(a->self, a->room_id, a->event_id, value))
		return;
	c = lattice_app_get_chat_controller(a->self->app, a->room_id);
	if (strcmp(value, "react") == 0)
		ask_react(a);
	else if (strcmp(value, "reply") == 0 && c != NULL)
	{
		lattice_chat_controller_set_reply_to(c, a->event_id);
		g_signal_emit(a->self, signals[SIGNAL_FOCUS_COMPOSER], 0);
	}
	else if (strcmp(value, "thread") == 0)
	{
		const gchar *root = lattice_timeline_item_get_thread_root(item);

		g_signal_emit(a->self, signals[SIGNAL_OPEN_THREAD], 0, a->room_id, root != NULL ? root : a->event_id);
	}
	else if (strcmp(value, "edit") == 0 && c != NULL)
	{
		g_autofree gchar *text = NULL;

		if (lattice_chat_controller_start_edit(c, a->event_id, &text))
			g_signal_emit(a->self, signals[SIGNAL_COMPOSER_TEXT], 0, text != NULL ? text : "");
		else
			say(a->self, "That message cannot be edited");
	}
	else if (strcmp(value, "pin") == 0 || strcmp(value, "unpin") == 0 || strcmp(value, "toggle-pin") == 0)
	{
		LatticeRoom *room = lattice_app_get_room(a->self->app, a->room_id);
		PinSaid *said;

		if (room == NULL)
			return;
		if (!lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN))
		{
			say(a->self, "You cannot pin messages in this room");
			return;
		}
		said = g_new0(PinSaid, 1);
		said->self = g_object_ref(a->self);
		said->pinned = strcmp(value, "toggle-pin") == 0 ? !lattice_room_is_pinned(room, a->event_id)
		                                                : strcmp(value, "pin") == 0;
		lattice_room_set_pinned_async(room, a->event_id, said->pinned, NULL, on_pin_set, said);
	}
	else if (strcmp(value, "forward") == 0 && (c == NULL || !lattice_chat_controller_can_forward(c, item)))
		say(a->self, "This message cannot be forwarded");
	else if (strcmp(value, "forward") == 0)
	{
		g_autoptr(GPtrArray) rooms = lattice_commands_room_candidates(a->self);

		lattice_minibuffer_read(a->self->minibuffer, "Forward to:", NULL, rooms, NULL, NULL, NULL, TRUE,
		                        on_forward_chosen, msg_ask_new(a->self, a->room_id, a->event_id, NULL),
		                        msg_ask_free);
	}
	else if (strcmp(value, "share") == 0 || strcmp(value, "copy-link") == 0)
	{
		g_autofree gchar *link = msg_link(a, item);

		if (link == NULL)
		{
			say(a->self, "No link for this message");
			return;
		}
		if (strcmp(value, "share") == 0)
		{
			g_autofree gchar *text = share_text(link);

			g_signal_emit(a->self, signals[SIGNAL_COPY_TEXT], 0, link);
			g_signal_emit(a->self, signals[SIGNAL_SHOW_TEXT], 0, "Share message", text);
			say(a->self, "Link copied");
		}
		else
			msg_copy(a, link, "Link copied");
	}
	else if (g_str_has_prefix(value, "copy-"))
	{
		LatticeCopyFormat format = strcmp(value, "copy-markdown") == 0 ? LATTICE_COPY_FORMAT_MARKDOWN
		                         : strcmp(value, "copy-org") == 0 ? LATTICE_COPY_FORMAT_ORG
		                         : LATTICE_COPY_FORMAT_PLAIN;
		g_autofree gchar *text = lattice_message_copy_text(lattice_timeline_item_get_body(item),
		                                                   lattice_timeline_item_get_formatted_body(item), format);

		msg_copy(a, text, format == LATTICE_COPY_FORMAT_MARKDOWN ? "Copied as Markdown"
		                  : format == LATTICE_COPY_FORMAT_ORG ? "Copied as org" : "Copied");
	}
	else if (strcmp(value, "save") == 0)
	{
		const gchar *name = lattice_timeline_item_get_media_filename(item);

		lattice_commands_save_attachment(a->self, lattice_timeline_item_get_media_mxc(item),
		                                 name != NULL && *name != '\0' ? name : lattice_timeline_item_get_body(item));
	}
	else if (strcmp(value, "retry-decrypt") == 0)
		say(a->self, lattice_app_retry_decryption(a->self->app, a->room_id, a->event_id)
		             ? "Retrying: asking your key backup for the key"
		             : "Nothing to retry: this session holds no key backup key (verify it, or restore the backup)");
	else if (strcmp(value, "source") == 0)
	{
		g_autofree gchar *text = lattice_timeline_item_describe_source(item);

		g_signal_emit(a->self, signals[SIGNAL_SHOW_TEXT], 0, "Message source", text);
	}
	else if (strcmp(value, "report") == 0)
		lattice_minibuffer_read(a->self->minibuffer, "Report: the reason (optional):", NULL, NULL, NULL, NULL, NULL,
		                        FALSE, on_report_reason, msg_ask_new(a->self, a->room_id, a->event_id, NULL),
		                        msg_ask_free);
	else if (strcmp(value, "remove") == 0 && (c == NULL || !lattice_chat_controller_can_redact(c, item)))
		say(a->self, "You cannot remove this message");
	else if (strcmp(value, "remove") == 0)
		lattice_minibuffer_read(a->self->minibuffer, "Remove: the reason (optional):", NULL, NULL, NULL, NULL, NULL,
		                        FALSE, on_remove_reason, msg_ask_new(a->self, a->room_id, a->event_id, NULL),
		                        msg_ask_free);
}

static void
ask_message_action(
	LatticeCommands *self,
	const gchar     *room_id,
	const gchar     *event_id
){
	g_autoptr(GPtrArray) choices = NULL;
	MsgAsk *a = msg_ask_new(self, room_id, event_id, NULL);
	LatticeTimelineItem *item = msg_item(a);
	g_autofree gchar *line = NULL;
	g_autofree gchar *prompt = NULL;

	if (item == NULL)
	{
		msg_ask_free(a);
		return;
	}
	choices = message_action_choices(self, room_id, item);
	line = lattice_pinned_messages_describe(item);
	prompt = g_strdup_printf("%.60s \xe2\x80\x94", line);
	lattice_minibuffer_read(self->minibuffer, prompt, NULL, choices, NULL, NULL, NULL, TRUE, on_message_action, a,
	                        msg_ask_free);
}

static void
on_message_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	MsgAsk *a = user_data;

	(void)candidate;
	if (value != NULL && *value != '\0' && a->self->app != NULL)
		ask_message_action(a->self, a->room_id, value);
}

/* M-x message-actions [EVENT-ID [ACTION]]: ACTION is one of the values
 * message_action_choices() offers ("react", "copy-markdown", ...), or
 * "toggle-pin" */
static void
cmd_message_actions(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) choices = NULL;

	(void)user_data;
	if (current_room(self, "act on a message") == NULL)
		return;
	if (argument != NULL && argument[0] == '$')
	{
		const gchar *space = strchr(argument, ' ');

		if (space == NULL)
		{
			ask_message_action(self, self->room_id, argument);
			return;
		}
		/* "$event ACTION": that action at once (the terminal's keys) */
		{
			g_autofree gchar *event_id = g_strndup(argument, (gsize)(space - argument));
			MsgAsk *a = msg_ask_new(self, self->room_id, event_id, NULL);

			while (*space == ' ')
				space++;
			on_message_action(space, NULL, a);
			msg_ask_free(a);
		}
		return;
	}
	choices = recent_message_choices(self, 50);
	if (choices->len == 0)
	{
		say(self, "No messages here (loaded so far)");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Message:", NULL, choices, NULL, NULL, NULL, TRUE, on_message_chosen,
	                        msg_ask_new(self, self->room_id, NULL, NULL), msg_ask_free);
}

/* ── search ──────────────────────────────────────────────────────────── */

/* How long typing must pause before a search runs. */
#define SEARCH_DEBOUNCE_MS (150)

/* What a search prompt shows before anything is typed. */
#define SEARCH_HELP "Words, \"phrases\", from:alice in:room has:image since:7d -word, or LQL"
/* The candidate value that fetches older messages, or stops that. */
#define SEARCH_OLDER_VALUE "lattice:search-older"

/*
 * Search:
 * One search prompt: what is typed is searched in the background (quick
 * search, or LQL when it is a query), the newest run cancelling the one
 * before; the results become the prompt's candidates as they arrive.  In
 * one room the prompt also says how far back it reached and offers to
 * fetch older messages (LatticeSearchReach), searching again after each
 * page; the prompt stays open with the typed words meanwhile.
 */
typedef struct
{
	LatticeCommands *commands;     /* ref */
	gchar           *room_id;      /* the room searched, or NULL for all */
	gchar           *input;        /* the input the results are for */
	gchar           *pending;      /* the input waiting for the debounce */
	guint            debounce_id;
	GCancellable    *cancel;
	gboolean         running;      /* a run is in flight for @input */
	gboolean         again;        /* more messages came since it started */
	gboolean         answered;     /* @rows are the answer to @input */
	guint            n_rows;       /* how many messages matched */
	GPtrArray       *rows;         /* LatticeCandidate*: what the search found */
	GPtrArray       *results;      /* LatticeCandidate*: the same and the offers */
	LatticeSearchReach *reach;     /* how far back @room_id is searched, or NULL */
	gulong           reach_changed_id;
	gulong           reach_fetched_id;
} Search;

static void
search_free(
	Search *search
){
	if (search->commands->search == search)
		search->commands->search = NULL;
	g_clear_handle_id(&search->debounce_id, g_source_remove);
	if (search->cancel != NULL)
		g_cancellable_cancel(search->cancel);
	g_clear_object(&search->cancel);
	if (search->reach != NULL)
	{
		g_signal_handler_disconnect(search->reach, search->reach_changed_id);
		g_signal_handler_disconnect(search->reach, search->reach_fetched_id);
		/* the prompt is gone: nothing more is fetched */
		lattice_search_reach_stop(search->reach);
		g_clear_object(&search->reach);
	}
	g_clear_object(&search->commands);
	g_free(search->room_id);
	g_free(search->input);
	g_free(search->pending);
	g_ptr_array_unref(search->rows);
	g_ptr_array_unref(search->results);
	g_free(search);
}

/* A candidate list holding one line that is not a result. */
static GPtrArray *
search_note(
	const gchar *text
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);

	g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, text, NULL, NULL));
	return out;
}

/* A cell, or "" when the result has no such column. */
static const gchar *
result_cell(
	LatticeQueryResult *result,
	guint               row,
	const gchar        *name
){
	gint column = lattice_query_result_find_column(result, name);
	const gchar *cell = column >= 0 ? lattice_query_result_get_cell(result, row, (guint)column) : NULL;

	return cell != NULL ? cell : "";
}

/*
 * search_candidates:
 *
 * A result as candidates.  A row that is a message (it has room_id and
 * event_id) reads "Sender: text" with "room · time" beside it, and jumps;
 * any other row (a summary) shows its cells.
 */
static GPtrArray *
search_candidates(
	LatticeQueryResult *result
){
	GPtrArray *out;
	guint n;
	guint r;

	out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	n = lattice_query_result_get_n_rows(result);
	if (n == 0)
	{
		g_ptr_array_unref(out);
		return search_note("No messages match");
	}
	for (r = 0; r < n; r++)
	{
		const gchar *room_id = lattice_query_result_get_row_room_id(result, r);
		const gchar *event_id = lattice_query_result_get_row_event_id(result, r);
		g_autofree gchar *label = NULL;
		g_autofree gchar *detail = NULL;
		g_autofree gchar *value = NULL;

		if (room_id != NULL && event_id != NULL)
		{
			const gchar *body = result_cell(result, r, "body");
			const gchar *kind = result_cell(result, r, "kind");
			gint ts = lattice_query_result_find_column(result, "ts");
			gdouble seconds = 0;

			if (ts >= 0)
				lattice_query_result_get_number(result, r, (guint)ts, &seconds);
			label = g_strdup_printf("%s: %s%s%s", result_cell(result, r, "sender_name"),
			                        *kind != '\0' ? "[" : "", *kind != '\0' ? kind : "",
			                        *kind != '\0' ? (*body != '\0' ? "] " : "]") : "");
			if (*body != '\0')
			{
				gchar *full = g_strconcat(label, body, NULL);

				g_free(label);
				label = full;
			}
			detail = g_strdup_printf("%s \xc2\xb7 %s", result_cell(result, r, "room"), result_cell(result, r, "ts"));
			value = g_strdup_printf("%s\n%s\n%" G_GINT64_FORMAT, room_id, event_id, (gint64)(seconds * 1000));
			g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_MESSAGE, label, detail, value));
		}
		else
		{
			GString *line = g_string_new(NULL);
			guint c;

			for (c = 0; c < lattice_query_result_get_n_columns(result); c++)
				g_string_append_printf(line, "%s%s", c > 0 ? "  " : "", lattice_query_result_get_cell(result, r, c));
			g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, line->str, NULL, NULL));
			g_string_free(line, TRUE);
		}
	}
	if (lattice_query_result_get_warning(result) != NULL)
		g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, lattice_query_result_get_warning(result),
		                                           NULL, NULL));
	return out;
}

/* the candidate value that runs the homeserver's search */
#define SEARCH_SERVER_VALUE "lattice:search-server"
/* with search.server ask, the server is offered below this many results */
#define SEARCH_SERVER_OFFER_BELOW (5)

/*
 * server_words:
 *
 * The plain words and "phrases" of a quick search, which is what the
 * homeserver's search can match: filters (from:, in:, has:, since:) and
 * exclusions (-word) are left out.  NULL when nothing is left.
 */
static gchar *
server_words(
	const gchar *input
){
	g_auto(GStrv) tokens = NULL;
	GString *out;
	guint i;

	if (input == NULL)
		return NULL;
	tokens = g_strsplit_set(input, " \t", -1);
	out = g_string_new(NULL);
	for (i = 0; tokens[i] != NULL; i++)
	{
		const gchar *t = tokens[i];

		if (*t == '\0' || *t == '-' || (strchr(t, ':') != NULL && *t != '"'))
			continue;
		for (; *t != '\0'; t++)
			if (*t != '"')
				g_string_append_c(out, *t);
		g_string_append_c(out, ' ');
	}
	g_strstrip(out->str);
	if (out->str[0] == '\0' || strlen(out->str) > 1024)
	{
		g_string_free(out, TRUE);
		return NULL;
	}
	return g_string_free(out, FALSE);
}

/* The LQL that asks the homeserver for @words (in @room_id, or anywhere). */
static gchar *
server_query(
	const gchar *words,
	const gchar *room_id
){
	GString *q = g_string_new("server_messages | filter contains(body, \"");
	const gchar *p;

	for (p = words; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(q, '\\');
		g_string_append_c(q, *p);
	}
	g_string_append(q, "\")");
	if (room_id != NULL)
		g_string_append_printf(q, " and room_id == \"%s\"", room_id);
	return g_string_free(q, FALSE);
}

/*
 * search_offer_server:
 *
 * search.server ask: offers "Search the server too" when this device
 * found few messages; always: with every search; never: not at all.
 * Only for quick searches with words in them; never sent by itself (the
 * words leave this computer only when the row is chosen).
 */
static void
search_offer_server(
	Search    *search,
	GPtrArray *candidates,
	guint      n_rows
){
	LatticeConfig *config = lattice_app_get_config(search->commands->app);
	g_autofree gchar *policy = config != NULL ? lattice_config_get_string(config, "search.server") : NULL;
	g_autofree gchar *words = NULL;
	g_autofree gchar *label = NULL;

	/* the offline demo has no server to ask */
	if (g_strcmp0(policy, "never") == 0 || lattice_query_is_lql(search->input) ||
	    lattice_app_get_demo(search->commands->app))
		return;
	if (g_strcmp0(policy, "always") != 0 && n_rows >= SEARCH_SERVER_OFFER_BELOW)
		return;
	words = server_words(search->input);
	if (words == NULL)
		return;
	label = g_strdup_printf("Search the server too: \xe2\x80\x9c%s\xe2\x80\x9d", words);
	g_ptr_array_add(candidates, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, label,
	                                                  "sends the words to your homeserver; not encrypted rooms",
	                                                  SEARCH_SERVER_VALUE));
}

/* Whether what was searched is @room_id's messages: not for a query, nor
 * for a quick search that names a room itself (in:). */
static gboolean
searches_its_room(
	Search *search
){
	const gchar *at;

	if (search->room_id == NULL || search->input == NULL || lattice_query_is_lql(search->input))
		return FALSE;
	for (at = strstr(search->input, "in:"); at != NULL; at = strstr(at + 1, "in:"))
		if (at == search->input || g_ascii_isspace(at[-1]) || at[-1] == '-')
			return FALSE;
	return TRUE;
}

/*
 * search_dup_note:
 *
 * The line under the results: how many there are, how far back the search
 * reached and what it left out.  NULL before there is an answer, and for
 * queries, which say for themselves what they read.
 */
static gchar *
search_dup_note(
	Search *search
){
	g_autofree gchar *reached = NULL;
	GString *out;

	if (!search->answered || (search->input != NULL && lattice_query_is_lql(search->input)))
	{
		/* the words are being changed while older messages come in */
		if (search->reach != NULL && lattice_search_reach_get_fetching(search->reach))
			return lattice_search_reach_dup_status(search->reach);
		return NULL;
	}
	out = g_string_new(NULL);
	if (search->n_rows >= LATTICE_QUERY_QUICK_LIMIT)
		g_string_append_printf(out, "Only the newest %u matches are listed: add a word to see fewer. ",
		                       LATTICE_QUERY_QUICK_LIMIT);
	else if (search->n_rows > 0)
		g_string_append_printf(out, "%u match%s. ", search->n_rows, search->n_rows == 1 ? "" : "es");
	if (search->reach != NULL && searches_its_room(search))
		reached = lattice_search_reach_dup_status(search->reach);
	else if (search->room_id == NULL && !lattice_app_get_demo(search->commands->app))
		reached = g_strdup("Only messages that are on this computer were searched. To look further back, open the chat "
		                   "and search in it.");
	if (reached != NULL)
		g_string_append(out, reached);
	return g_strchomp(g_string_free(out, FALSE));
}

/*
 * search_compose:
 *
 * The prompt's candidates again: what was found, then the offer to fetch
 * older messages (or to stop that), and the note.
 */
static void
search_compose(
	Search *search
){
	LatticeMinibuffer *mb = search->commands->minibuffer;
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autofree gchar *note = search_dup_note(search);
	g_autofree gchar *offer = NULL;
	g_autofree gchar *detail = NULL;
	guint i;

	for (i = 0; i < search->rows->len; i++)
		g_ptr_array_add(out, lattice_candidate_copy(g_ptr_array_index(search->rows, i)));
	/* a fetch that runs can always be stopped, whatever is typed now */
	if (search->reach != NULL && ((search->answered && searches_its_room(search)) ||
	                              lattice_search_reach_get_fetching(search->reach)))
		offer = lattice_search_reach_dup_action(search->reach, &detail);
	if (offer != NULL)
		g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_ACTION, offer, detail, SEARCH_OLDER_VALUE));
	g_ptr_array_unref(search->results);
	search->results = out;
	lattice_minibuffer_set_note(mb, note);
	lattice_minibuffer_refresh(mb);
	/* nothing found: the offer is what RET does, without looking for it */
	if (offer != NULL && search->answered && search->n_rows == 0 && lattice_minibuffer_get_selected(mb) == 0)
		lattice_minibuffer_select(mb, SEARCH_OLDER_VALUE);
}

/* Shows @candidates (taken); @answered: they are the answer to @input. */
static void
search_show(
	Search    *search,
	GPtrArray *candidates,
	gboolean   answered,
	guint      n_rows
){
	g_ptr_array_unref(search->rows);
	search->rows = candidates;
	search->answered = answered;
	search->n_rows = n_rows;
	search_compose(search);
}

static void search_run(Search *search);

static void
on_search_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Search *search = user_data;
	g_autoptr(LatticeQueryResult) answer = NULL;
	g_autoptr(GError) error = NULL;

	answer = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;   /* a newer search took over; @search may be gone */
	search->running = FALSE;
	if (answer == NULL)
	{
		/* the first line of the message: the rest points at a column */
		g_auto(GStrv) lines = g_strsplit(error->message, "\n", 2);

		search->again = FALSE;
		search_show(search, search_note(lines[0]), FALSE, 0);
		return;
	}
	{
		GPtrArray *candidates = search_candidates(answer);

		search_offer_server(search, candidates, lattice_query_result_get_n_rows(answer));
		search_show(search, candidates, TRUE, lattice_query_result_get_n_rows(answer));
	}
	/* a page arrived while this ran: it may hold more matches */
	if (search->again)
		search_run(search);
}

/*
 * search_run:
 *
 * Searches @input.  Used for new words and, with the same words, when
 * older messages arrived: the results stay on screen until the new ones
 * are in.
 */
static void
search_run(
	Search *search
){
	LatticeApp *app = search->commands->app;
	g_autofree gchar *query = NULL;
	g_autoptr(GError) error = NULL;

	search->again = FALSE;
	if (app == NULL || search->input == NULL || *search->input == '\0')
		return;
	query = lattice_query_quick_to_lql(search->input, search->room_id, &error);
	if (query == NULL)
	{
		search_show(search, search_note(error->message), FALSE, 0);
		return;
	}
	if (search->cancel != NULL)
		g_cancellable_cancel(search->cancel);
	g_clear_object(&search->cancel);
	search->cancel = g_cancellable_new();
	search->running = TRUE;
	/* the cancellable outlives @search's use: a cancelled run never
	 * touches it (on_search_done returns first) */
	lattice_query_engine_run_async(lattice_app_get_query_engine(app), query, search->cancel, on_search_done, search);
}

/* The debounce passed: search what is typed now. */
static gboolean
on_search_debounce(
	gpointer user_data
){
	Search *search = user_data;

	search->debounce_id = 0;
	search->running = FALSE;
	search->again = FALSE;
	g_free(search->input);
	search->input = g_steal_pointer(&search->pending);
	if (search->cancel != NULL)
		g_cancellable_cancel(search->cancel);
	g_clear_object(&search->cancel);
	if (search->input == NULL || *g_strstrip(search->input) == '\0')
		search_show(search, search_note(SEARCH_HELP), FALSE, 0);
	else
		search_run(search);
	return G_SOURCE_REMOVE;
}

/* The reach was worked out, a fetch started, ended or moved on. */
static void
on_reach_changed(
	LatticeSearchReach *reach,
	gpointer            user_data
){
	(void)reach;
	search_compose(user_data);
}

/*
 * on_reach_fetched:
 *
 * Older messages can be searched now.  A search that runs is let finish
 * (cancelling it for every page would show nothing until the fetch ends)
 * and runs again after.
 */
static void
on_reach_fetched(
	LatticeSearchReach *reach,
	gpointer            user_data
){
	Search *search = user_data;

	(void)reach;
	if (search->running || search->debounce_id != 0)
		search->again = search->running;
	else
		search_run(search);
}

/* The offer under the results was chosen: the prompt stays open. */
static void
on_search_action(
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Search *search = user_data;

	if (search->reach == NULL || g_strcmp0(lattice_candidate_get_value(candidate), SEARCH_OLDER_VALUE) != 0)
		return;
	if (lattice_search_reach_get_fetching(search->reach))
		lattice_search_reach_stop(search->reach);
	else
		lattice_search_reach_fetch(search->reach);
}

/* The prompt's completer: the latest results; a new input searches. */
static GPtrArray *
search_complete(
	const gchar  *input,
	gchar       **query,
	gpointer      user_data
){
	Search *search = user_data;

	/* results are already what the input asked for: show them all */
	*query = g_strdup("");
	if (g_strcmp0(input, search->input) != 0 && g_strcmp0(input, search->pending) != 0)
	{
		g_free(search->pending);
		search->pending = g_strdup(input);
		g_clear_handle_id(&search->debounce_id, g_source_remove);
		search->debounce_id = g_timeout_add(SEARCH_DEBOUNCE_MS, on_search_debounce, search);
	}
	return g_ptr_array_ref(search->results);
}

/* The prompt finished: jump to a message, or open what was typed as a query. */
static void
on_search_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Search *search = user_data;
	LatticeCommands *self = search->commands;
	LatticeApp *app = self->app;
	const gchar *typed = search->pending != NULL ? search->pending : search->input;

	if (value == NULL)
		return;
	if (app != NULL && typed != NULL && *typed != '\0')
		lattice_query_engine_add_history(lattice_app_get_query_engine(app), typed);
	if (candidate != NULL && g_strcmp0(lattice_candidate_get_value(candidate), SEARCH_SERVER_VALUE) == 0)
	{
		g_autofree gchar *words = server_words(typed);
		g_autofree gchar *query = words != NULL ? server_query(words, search->room_id) : NULL;

		if (query != NULL)
			g_signal_emit(self, signals[SIGNAL_OPEN_QUERY], 0, query);
		return;
	}
	if (candidate != NULL && lattice_candidate_get_kind(candidate) == LATTICE_CANDIDATE_MESSAGE)
	{
		g_auto(GStrv) parts = g_strsplit(lattice_candidate_get_value(candidate), "\n", 3);

		if (g_strv_length(parts) == 3)
		{
			LatticeTimelineModel *timeline = app != NULL ? lattice_app_get_timeline(app, parts[0]) : NULL;

			/* far back: the history between here and there loads first */
			if (timeline != NULL && lattice_timeline_model_lookup(timeline, parts[1], NULL) == NULL)
				say(self, "Going back to that message\xe2\x80\xa6");
			g_signal_emit(self, signals[SIGNAL_OPEN_EVENT], 0, parts[0], parts[1],
			              g_ascii_strtoll(parts[2], NULL, 10));
		}
		return;
	}
	/* a summary, or RET on a query: the query pane shows the whole result */
	if (typed != NULL && *typed != '\0')
	{
		g_autofree gchar *query = lattice_query_quick_to_lql(typed, search->room_id, NULL);

		g_signal_emit(self, signals[SIGNAL_OPEN_QUERY], 0, query != NULL ? query : typed);
	}
}

/* Opens a search prompt over @room_id (NULL: every room). */
static void
search_prompt(
	LatticeCommands *self,
	const gchar     *prompt,
	const gchar     *room_id,
	const gchar     *initial
){
	Search *search;

	if (self->app == NULL)
		return;
	search = g_new0(Search, 1);
	search->commands = g_object_ref(self);
	search->room_id = g_strdup(room_id);
	search->rows = search_note(SEARCH_HELP);
	search->results = search_note(SEARCH_HELP);
	/* the completer and the done callback share @search: the done
	 * callback's destroy frees it, as it runs last (the minibuffer lets go
	 * of the completer's data before it answers) */
	lattice_minibuffer_read(self->minibuffer, prompt, initial, NULL, search_complete, search, NULL, FALSE,
	                        on_search_chosen, search, (GDestroyNotify)search_free);
	/* after the prompt opened: that closes an earlier search first */
	self->search = search;
	lattice_minibuffer_set_action(self->minibuffer, on_search_action, search, NULL);
	if (room_id == NULL)
		return;
	search->reach = lattice_search_reach_new(self->app, room_id);
	search->reach_changed_id = g_signal_connect(search->reach, "changed", G_CALLBACK(on_reach_changed), search);
	search->reach_fetched_id = g_signal_connect(search->reach, "fetched", G_CALLBACK(on_reach_fetched), search);
}

static void
cmd_search_all(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	search_prompt(self, "Search all rooms:", NULL, argument);
}

static void
cmd_search_room(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeRoom *room;
	g_autofree gchar *prompt = NULL;

	room = (self->app != NULL && self->room_id != NULL) ? lattice_app_get_room(self->app, self->room_id) : NULL;
	/* no room to search: every room, rather than nothing */
	if (room == NULL)
	{
		cmd_search_all(self, argument, user_data);
		return;
	}
	prompt = g_strdup_printf("Search %s:", lattice_room_get_display_name(room));
	search_prompt(self, prompt, self->room_id, argument);
}

static void
cmd_find_attachments(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autofree gchar *initial = NULL;

	(void)user_data;
	initial = g_strconcat("has:media ", argument != NULL ? argument : "", NULL);
	search_prompt(self, "Find attachments:", NULL, initial);
}

static void
cmd_query(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	g_signal_emit(self, signals[SIGNAL_OPEN_QUERY], 0, argument != NULL ? argument : "");
}

static void
on_saved_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (value != NULL && *value != '\0')
		g_signal_emit(user_data, signals[SIGNAL_OPEN_QUERY], 0, value);
}

/* saved-queries and query-history: pick one, the query pane runs it. */
static void
pick_query(
	LatticeCommands *self,
	gboolean         saved
){
	g_autoptr(GPtrArray) candidates = NULL;
	LatticeQueryEngine *engine;
	guint i;

	if (self->app == NULL)
		return;
	engine = lattice_app_get_query_engine(self->app);
	candidates = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	if (saved)
	{
		g_autoptr(GPtrArray) entries = lattice_query_engine_get_saved(engine);

		for (i = 0; i < entries->len; i++)
		{
			LatticeQueryCompletion *entry = g_ptr_array_index(entries, i);

			g_ptr_array_add(candidates,
			                lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, lattice_query_completion_get_label(entry),
			                                      lattice_query_completion_get_detail(entry),
			                                      lattice_query_completion_get_insert_text(entry)));
		}
	}
	else
	{
		g_auto(GStrv) history = lattice_query_engine_get_history(engine);

		for (i = 0; history[i] != NULL; i++)
			g_ptr_array_add(candidates, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, history[i], NULL, history[i]));
	}
	if (candidates->len == 0)
	{
		say(self, saved ? "No saved queries yet: C-c C-s in the query pane saves one (search.saved)"
		                : "No queries yet");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, saved ? "Saved query:" : "Past query:", NULL, candidates, NULL, NULL,
	                        NULL, TRUE, on_saved_chosen, g_object_ref(self), g_object_unref);
}

/* ── send later: M-x scheduled-messages ──────────────────────────────── */

typedef struct
{
	LatticeCommands *self;   /* ref */
	gchar           *id;     /* the scheduled message */
	gchar           *room_id;
} LaterAsk;

static void
later_ask_free(
	LaterAsk *ask
){
	g_clear_object(&ask->self);
	g_free(ask->id);
	g_free(ask->room_id);
	g_free(ask);
}

/* What to do with the chosen message: send now, edit, cancel. */
static void
on_later_action(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LaterAsk *ask = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	(void)candidate;
	if (value == NULL || ask->self->app == NULL)
		return;
	if (strcmp(value, "send") == 0)
	{
		if (lattice_app_send_scheduled_now(ask->self->app, ask->id, &error))
			say(ask->self, "Sent");
		else
			say(ask->self, error->message);
	}
	else if (strcmp(value, "edit") == 0 || strcmp(value, "cancel") == 0)
	{
		text = lattice_app_cancel_scheduled(ask->self->app, ask->id, &error);
		if (text == NULL)
		{
			say(ask->self, error->message);
			return;
		}
		if (strcmp(value, "cancel") == 0)
		{
			say(ask->self, "Cancelled");
			return;
		}
		/* back to the composer of its room, to change and schedule again */
		if (ask->room_id != NULL)
			g_signal_emit(ask->self, signals[SIGNAL_OPEN_ROOM], 0, ask->room_id);
		g_signal_emit(ask->self, signals[SIGNAL_COMPOSER_TEXT], 0, text);
		say(ask->self, "Cancelled; the text is back in the composer");
	}
}

static void
on_later_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	g_autoptr(GPtrArray) actions = NULL;
	GListModel *list;
	LaterAsk *ask;
	guint n;
	guint i;

	(void)candidate;
	if (value == NULL || self->app == NULL)
		return;
	list = lattice_app_get_scheduled_messages(self->app);
	n = list != NULL ? g_list_model_get_n_items(list) : 0;
	ask = g_new0(LaterAsk, 1);
	ask->self = g_object_ref(self);
	ask->id = g_strdup(value);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeScheduledMessage) m = g_list_model_get_item(list, i);

		if (g_strcmp0(lattice_scheduled_message_get_id(m), value) == 0)
			ask->room_id = g_strdup(lattice_scheduled_message_get_room_id(m));
	}
	actions = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_ptr_array_add(actions, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Send now", NULL, "send"));
	g_ptr_array_add(actions, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Edit",
	                                               "cancel it and put the text back in the composer", "edit"));
	g_ptr_array_add(actions, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Cancel", "never send it", "cancel"));
	lattice_minibuffer_read(self->minibuffer, "Scheduled message:", NULL, actions, NULL, NULL, NULL, TRUE,
	                        on_later_action, ask, (GDestroyNotify)later_ask_free);
}

/* M-x scheduled-messages: the account's messages waiting to be sent later. */
static void
cmd_scheduled_messages(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) candidates = NULL;
	GListModel *list;
	guint n;
	guint i;

	(void)argument;
	(void)user_data;
	if (self->app == NULL)
		return;
	list = lattice_app_get_scheduled_messages(self->app);
	n = list != NULL ? g_list_model_get_n_items(list) : 0;
	if (n == 0)
	{
		say(self, "Nothing is scheduled: /later 30m text sends a message later");
		return;
	}
	candidates = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeScheduledMessage) m = g_list_model_get_item(list, i);
		g_autofree gchar *line = lattice_scheduled_message_describe(m);
		LatticeRoom *room = lattice_app_get_room(self->app, lattice_scheduled_message_get_room_id(m));

		g_ptr_array_add(candidates, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, line,
		                                                  room != NULL ? lattice_room_get_display_name(room) : NULL,
		                                                  lattice_scheduled_message_get_id(m)));
	}
	lattice_minibuffer_read(self->minibuffer, "Scheduled:", NULL, candidates, NULL, NULL, NULL, TRUE,
	                        on_later_chosen, g_object_ref(self), g_object_unref);
}

static void
cmd_saved_queries(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	pick_query(self, TRUE);
}

static void
cmd_query_history(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	pick_query(self, FALSE);
}

static void
on_room_indexed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCommands) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	gint64 rows;

	rows = lattice_app_index_room_finish(LATTICE_APP(source), result, &error);
	if (rows < 0)
		text = g_strdup_printf("Indexing failed: %s", error->message);
	else
		text = g_strdup_printf("Indexed %" G_GINT64_FORMAT " message%s of this room for search", rows,
		                       rows == 1 ? "" : "s");
	say(self, text);
}

/* reindex-room, and backfill-room [DAYS] (default 30). */
static void
index_room(
	LatticeCommands *self,
	guint            days
){
	if (current_room(self, days > 0 ? "fetch its history" : "index it") == NULL)
		return;
	say(self, days > 0 ? "Fetching older history for search\xe2\x80\xa6" : "Indexing this room for search\xe2\x80\xa6");
	lattice_app_index_room_async(self->app, self->room_id, days, NULL, on_room_indexed, g_object_ref(self));
}

static void
cmd_reindex_room(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)argument;
	(void)user_data;
	index_room(self, 0);
}

static void
cmd_backfill_room(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	gint64 days;

	(void)user_data;
	days = argument != NULL && *argument != '\0' ? g_ascii_strtoll(argument, NULL, 10) : 30;
	index_room(self, (guint)CLAMP(days, 1, 3650));
}

/* ── smart folders ───────────────────────────────────────────────────── */

/**
 * lattice_commands_open_smart_folder:
 * @self: a #LatticeCommands
 * @id: a smart folder's id (lattice_room_list_item_get_smart_folder_id())
 *
 * Opens a smart folder: nothing in it is new any more
 * (lattice_smart_folders_mark_seen()) and ::open-query shows its query in
 * the frontend's query pane, run, with rows that jump to their messages.
 * The frontends call it when a folder's row is chosen in the room list.
 *
 * |[<!-- language="C" -->
 * const gchar *folder = lattice_room_list_item_get_smart_folder_id(item);
 *
 * if (folder != NULL)
 *     lattice_commands_open_smart_folder(commands, folder);
 * ]|
 *
 * Returns: %FALSE if there is no such folder
 */
gboolean
lattice_commands_open_smart_folder(
	LatticeCommands *self,
	const gchar     *id
){
	LatticeSmartFolders *folders;
	LatticeSmartFolder *folder;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	if (self->app == NULL)
		return FALSE;
	folders = lattice_app_get_smart_folders(self->app);
	folder = lattice_smart_folders_lookup(folders, id);
	if (folder == NULL)
		return FALSE;
	lattice_smart_folders_mark_seen(folders, lattice_smart_folder_get_id(folder));
	g_signal_emit(self, signals[SIGNAL_OPEN_QUERY], 0, lattice_smart_folder_get_query(folder));
	return TRUE;
}

typedef void (*FolderNext)(LatticeCommands *self, const gchar *id);

typedef struct
{
	LatticeCommands *self;     /* ref */
	FolderNext       next;
	gchar           *id;       /* the folder being edited, or NULL */
	gchar           *text;     /* what an earlier prompt gave */
} FolderPrompt;

static FolderPrompt *
folder_prompt_new(
	LatticeCommands *self,
	FolderNext       next,
	const gchar     *id,
	const gchar     *text
){
	FolderPrompt *prompt = g_new0(FolderPrompt, 1);

	prompt->self = g_object_ref(self);
	prompt->next = next;
	prompt->id = g_strdup(id);
	prompt->text = g_strdup(text);
	return prompt;
}

static void
folder_prompt_free(
	gpointer data
){
	FolderPrompt *prompt = data;

	g_object_unref(prompt->self);
	g_free(prompt->id);
	g_free(prompt->text);
	g_free(prompt);
}

static void
on_folder_picked(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;

	(void)candidate;
	if (value != NULL && *value != '\0')
		prompt->next(prompt->self, value);
}

/*
 * pick_folder:
 *
 * The folder a command acts on: the one @argument names (its name or id),
 * else one chosen in the minibuffer; then @next with its id.
 */
static void
pick_folder(
	LatticeCommands *self,
	const gchar     *prompt,
	const gchar     *argument,
	FolderNext       next
){
	g_autoptr(GPtrArray) candidates = NULL;
	LatticeSmartFolders *folders;
	LatticeSmartFolder *folder;
	GListModel *list;
	guint n;
	guint i;

	if (self->app == NULL)
		return;
	folders = lattice_app_get_smart_folders(self->app);
	if (argument != NULL && *argument != '\0')
	{
		folder = lattice_smart_folders_find(folders, argument);
		if (folder == NULL)
		{
			say(self, "There is no such smart folder");
			return;
		}
		next(self, lattice_smart_folder_get_id(folder));
		return;
	}
	list = lattice_smart_folders_get_folders(folders);
	n = g_list_model_get_n_items(list);
	if (n == 0)
	{
		say(self, "No smart folders yet: C-c C-f in the query pane, or M-x smart-folder-new");
		return;
	}
	candidates = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeSmartFolder) item = g_list_model_get_item(list, i);

		g_ptr_array_add(candidates,
		                lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, lattice_smart_folder_get_name(item),
		                                      lattice_smart_folder_get_query(item), lattice_smart_folder_get_id(item)));
	}
	lattice_minibuffer_read(self->minibuffer, prompt, NULL, candidates, NULL, NULL, NULL, TRUE, on_folder_picked,
	                        folder_prompt_new(self, next, NULL, NULL), folder_prompt_free);
}

static void
open_folder_next(
	LatticeCommands *self,
	const gchar     *id
){
	lattice_commands_open_smart_folder(self, id);
}

/* smart-folder-new: the name, once the query is known */
static void
on_new_folder_name(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;
	g_autoptr(GError) error = NULL;
	LatticeSmartFolder *folder;
	g_autofree gchar *text = NULL;

	(void)candidate;
	if (value == NULL || prompt->self->app == NULL)
		return;
	folder = lattice_smart_folders_add(lattice_app_get_smart_folders(prompt->self->app), value, prompt->text, &error);
	if (folder == NULL)
	{
		say(prompt->self, error->message);
		return;
	}
	text = g_strdup_printf("Smart folder \xe2\x80\x9c%s\xe2\x80\x9d added: M-x smart-folder-watch notifies of new matches",
	                       lattice_smart_folder_get_name(folder));
	say(prompt->self, text);
}

static void
ask_new_folder_name(
	LatticeCommands *self,
	const gchar     *query
){
	g_autoptr(GError) error = NULL;

	if (!lattice_smart_folders_check_query(lattice_app_get_smart_folders(self->app), query, &error))
	{
		say(self, error->message);
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Smart folder name:", NULL, NULL, NULL, NULL, NULL, FALSE,
	                        on_new_folder_name, folder_prompt_new(self, NULL, NULL, query), folder_prompt_free);
}

static void
on_new_folder_query(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;

	(void)candidate;
	if (value != NULL && *value != '\0' && prompt->self->app != NULL)
		ask_new_folder_name(prompt->self, value);
}

/* smart-folder-new [QUERY]: the query (the newest past one offered),
 * then a name */
static void
cmd_smart_folder_new(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_auto(GStrv) history = NULL;

	(void)user_data;
	if (self->app == NULL)
		return;
	if (argument != NULL && *argument != '\0')
	{
		ask_new_folder_name(self, argument);
		return;
	}
	history = lattice_query_engine_get_history(lattice_app_get_query_engine(self->app));
	lattice_minibuffer_read(self->minibuffer, "Smart folder query:",
	                        history[0] != NULL ? history[0] : "messages | filter ", NULL, NULL, NULL, NULL, FALSE,
	                        on_new_folder_query, folder_prompt_new(self, NULL, NULL, NULL), folder_prompt_free);
}

/* smart-folder-edit: the name, then the query */
static void
on_edit_folder_query(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;
	LatticeSmartFolders *folders;
	g_autoptr(GError) error = NULL;

	(void)candidate;
	if (value == NULL || prompt->self->app == NULL)
		return;
	folders = lattice_app_get_smart_folders(prompt->self->app);
	if (!lattice_smart_folders_rename(folders, prompt->id, prompt->text, &error) ||
	    !lattice_smart_folders_update(folders, prompt->id, value, &error))
	{
		say(prompt->self, error->message);
		return;
	}
	say(prompt->self, "Smart folder changed");
}

static void
on_edit_folder_name(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;
	LatticeSmartFolder *folder;

	(void)candidate;
	if (value == NULL || prompt->self->app == NULL)
		return;
	folder = lattice_smart_folders_lookup(lattice_app_get_smart_folders(prompt->self->app), prompt->id);
	if (folder == NULL)
		return;
	lattice_minibuffer_read(prompt->self->minibuffer, "Query:", lattice_smart_folder_get_query(folder), NULL, NULL,
	                        NULL, NULL, FALSE, on_edit_folder_query,
	                        folder_prompt_new(prompt->self, NULL, prompt->id, value), folder_prompt_free);
}

static void
edit_folder_next(
	LatticeCommands *self,
	const gchar     *id
){
	LatticeSmartFolder *folder = lattice_smart_folders_lookup(lattice_app_get_smart_folders(self->app), id);

	if (folder == NULL)
		return;
	lattice_minibuffer_read(self->minibuffer, "Name:", lattice_smart_folder_get_name(folder), NULL, NULL, NULL, NULL,
	                        FALSE, on_edit_folder_name, folder_prompt_new(self, NULL, id, NULL), folder_prompt_free);
}

static void
cmd_smart_folder_edit(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	pick_folder(self, "Edit smart folder:", argument, edit_folder_next);
}

/* smart-folder-delete: asks first */
static void
on_delete_folder_answer(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;

	(void)candidate;
	if (g_strcmp0(value, "yes") != 0 || prompt->self->app == NULL)
		return;
	if (lattice_smart_folders_remove(lattice_app_get_smart_folders(prompt->self->app), prompt->id))
		say(prompt->self, "Smart folder deleted");
}

static void
delete_folder_next(
	LatticeCommands *self,
	const gchar     *id
){
	g_autoptr(GPtrArray) answers = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	LatticeSmartFolder *folder = lattice_smart_folders_lookup(lattice_app_get_smart_folders(self->app), id);
	g_autofree gchar *question = NULL;

	if (folder == NULL)
		return;
	g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "no", "keep it", "no"));
	g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "yes",
	                                               "delete it on every device of the account", "yes"));
	question = g_strdup_printf("Delete \xe2\x80\x9c%s\xe2\x80\x9d?", lattice_smart_folder_get_name(folder));
	lattice_minibuffer_read(self->minibuffer, question, NULL, answers, NULL, NULL, NULL, TRUE,
	                        on_delete_folder_answer, folder_prompt_new(self, NULL, id, NULL), folder_prompt_free);
}

static void
cmd_smart_folder_delete(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	pick_folder(self, "Delete smart folder:", argument, delete_folder_next);
}

/* smart-folder-watch: on, on quietly, or off */
static void
on_watch_folder_answer(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	FolderPrompt *prompt = user_data;
	g_autoptr(GError) error = NULL;
	gboolean on;
	gboolean quiet;

	(void)candidate;
	if (value == NULL || prompt->self->app == NULL)
		return;
	on = strcmp(value, "off") != 0;
	quiet = strcmp(value, "quiet") == 0;
	if (!lattice_smart_folders_set_watch(lattice_app_get_smart_folders(prompt->self->app), prompt->id, on, quiet,
	                                     &error))
	{
		say(prompt->self, error->message);
		return;
	}
	say(prompt->self, !on ? "No longer watched"
	                      : quiet ? "Watched quietly: new matches notify without a sound"
	                              : "Watched: new matches notify");
}

static void
watch_folder_next(
	LatticeCommands *self,
	const gchar     *id
){
	g_autoptr(GPtrArray) answers = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	LatticeSmartFolder *folder = lattice_smart_folders_lookup(lattice_app_get_smart_folders(self->app), id);

	if (folder == NULL)
		return;
	g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "on", "notify of new matches", "on"));
	g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "quiet", "notify without a sound",
	                                               "quiet"));
	g_ptr_array_add(answers, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "off", "stop watching", "off"));
	lattice_minibuffer_read(self->minibuffer, lattice_smart_folder_get_watch(folder) ? "Watch (now on):"
	                                                                                 : "Watch (now off):",
	                        NULL, answers, NULL, NULL, NULL, TRUE, on_watch_folder_answer,
	                        folder_prompt_new(self, NULL, id, NULL), folder_prompt_free);
}

static void
cmd_smart_folder_watch(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	pick_folder(self, "Watch smart folder:", argument, watch_folder_next);
}

static void
on_address_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeCommands) self = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		say(self, "The room's addresses are changed");
	else
		say(self, error->message);
}

/* What was asked for: a word for what to do, and the address. */
static void
run_room_address(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	LatticeRoom *room = self->app != NULL && self->room_id != NULL ? lattice_app_get_room(self->app, self->room_id) : NULL;
	g_auto(GStrv) words = NULL;
	g_autofree gchar *address = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *what;

	(void)candidate;
	if (value == NULL || room == NULL)
		return;
	words = g_strsplit_set(value, " \t", 2);
	what = words[0] != NULL ? words[0] : "";
	if (words[0] != NULL && words[1] != NULL)
		g_strstrip(words[1]);
	if (strcmp(what, "main") == 0 && words[1] != NULL && strcmp(words[1], "none") == 0)
		address = NULL;
	else if (words[0] == NULL || words[1] == NULL)
	{
		say(self, "add NAME, remove NAME, main NAME (or none), publish NAME, unpublish NAME");
		return;
	}
	else if ((address = lattice_room_normalize_address(room, words[1], &error)) == NULL)
	{
		say(self, error->message);
		return;
	}
	if (strcmp(what, "add") == 0)
		lattice_room_add_local_address_async(room, address, NULL, on_address_done, g_object_ref(self));
	else if (strcmp(what, "remove") == 0)
		lattice_room_remove_local_address_async(room, address, NULL, on_address_done, g_object_ref(self));
	else if (strcmp(what, "main") == 0 || strcmp(what, "publish") == 0 || strcmp(what, "unpublish") == 0)
	{
		g_auto(GStrv) others = lattice_room_get_other_addresses(room);
		g_autoptr(GPtrArray) next = g_ptr_array_new();
		gboolean first = strcmp(what, "main") == 0;
		const gchar *main_address = first ? address : lattice_room_get_canonical_alias(room);
		guint i;

		/* the whole list is written: one that is not known yet would be
		 * written empty */
		if (!lattice_room_get_ready(room))
		{
			say(self, "The room is still loading: try again in a moment");
			return;
		}
		/* the main address is published too, and goes like any other */
		if (strcmp(what, "unpublish") == 0 && g_strcmp0(main_address, address) == 0)
			main_address = NULL;
		for (i = 0; others[i] != NULL; i++)
			if (strcmp(what, "unpublish") != 0 || g_strcmp0(others[i], address) != 0)
				g_ptr_array_add(next, others[i]);
		if (strcmp(what, "publish") == 0)
			g_ptr_array_add(next, address);
		g_ptr_array_add(next, NULL);
		lattice_room_publish_addresses_async(room, main_address,
		                                     (const gchar * const *)next->pdata, NULL, on_address_done,
		                                     g_object_ref(self));
	}
	else
		say(self, "add NAME, remove NAME, main NAME (or none), publish NAME, unpublish NAME");
}

/* room-address [WHAT NAME]: the open room's addresses */
static void
cmd_room_address(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeRoom *room = self->app != NULL && self->room_id != NULL ? lattice_app_get_room(self->app, self->room_id) : NULL;
	g_autofree gchar *prompt = NULL;
	const gchar *now;

	(void)user_data;
	if (room == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	if (argument != NULL && *argument != '\0')
	{
		run_room_address(argument, NULL, self);
		return;
	}
	now = lattice_room_get_canonical_alias(room);
	prompt = g_strdup_printf("Address (now %s; add, remove, main, publish, unpublish NAME):", now != NULL ? now : "none");
	lattice_minibuffer_read(self->minibuffer, prompt, NULL, NULL, NULL, NULL, NULL, FALSE, run_room_address, self, NULL);
}

/* toggle-room-media: whether the open room's pictures wait for a click */
static void
cmd_toggle_room_media(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GError) error = NULL;
	const gchar *room_id = lattice_commands_get_room_id(self);
	gboolean hidden;

	(void)argument;
	(void)user_data;
	if (self->app == NULL || room_id == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	hidden = !lattice_app_get_room_media_hidden(self->app, room_id);
	if (!lattice_app_set_room_media_hidden(self->app, room_id, hidden, &error))
		say(self, error->message);
	else
		say(self, hidden ? "This room's pictures and video previews are hidden on this device"
		                 : "This room's pictures and video previews are shown");
}

/* mute-room [NAME]: this device's notifications of a room, off or on again */
static void
on_mute_room_picked(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean muted;

	(void)candidate;
	if (value == NULL || self->app == NULL)
		return;
	muted = !lattice_app_get_room_muted(self->app, value);
	if (!lattice_app_set_room_muted(self->app, value, muted, &error))
		say(self, error->message);
	else
		say(self, muted ? "Muted on this device: this room no longer notifies" : "This room notifies again");
}

static void
cmd_mute_room(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autoptr(GPtrArray) rooms = lattice_commands_room_candidates(self);
	guint i;

	(void)user_data;
	for (i = 0; i < rooms->len; i++)
	{
		const LatticeCandidate *room = g_ptr_array_index(rooms, i);
		const gchar *id = lattice_candidate_get_value(room);
		const gchar *name = lattice_candidate_get_label(room);

		if (argument != NULL && *argument != '\0' &&
		    (g_strcmp0(argument, id) == 0 || (name != NULL && g_ascii_strcasecmp(argument, name) == 0)))
		{
			on_mute_room_picked(id, NULL, self);
			return;
		}
		/* the room on show first: it is the one meant, more often than not */
		g_ptr_array_insert(choices, g_strcmp0(id, self->room_id) == 0 ? 0 : -1,
		                   lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, name,
		                                         lattice_app_get_room_muted(self->app, id)
		                                         ? "muted on this device" : "notifies", id));
	}
	if (choices->len == 0)
	{
		say(self, "No rooms");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Mute or unmute room:", NULL, choices, NULL, NULL, NULL, TRUE,
	                        on_mute_room_picked, self, NULL);
}

/* mute-space [NAME]: this device's notifications of a space, off or on again */
static void
on_mute_space_picked(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean muted;

	(void)candidate;
	if (value == NULL || self->app == NULL)
		return;
	muted = !lattice_app_get_space_muted(self->app, value);
	if (!lattice_app_set_space_muted(self->app, value, muted, &error))
		say(self, error->message);
	else
		say(self, muted ? "Muted on this device: rooms in this space no longer notify"
		                : "Rooms in this space notify again");
}

static void
cmd_mute_space(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(GPtrArray) choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_autoptr(GListModel) spaces = NULL;
	LatticeRoomListModel *rooms = self->app != NULL ? lattice_app_get_rooms(self->app) : NULL;
	guint i;

	(void)user_data;
	spaces = rooms != NULL ? lattice_room_list_model_list_spaces(rooms) : NULL;
	for (i = 0; spaces != NULL && i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) space = g_list_model_get_item(spaces, i);
		const gchar *id = lattice_room_list_item_get_room_id(space);
		const gchar *name = lattice_room_list_item_get_name(space);

		if (argument != NULL && *argument != '\0' &&
		    (g_strcmp0(argument, id) == 0 || g_ascii_strcasecmp(argument, name) == 0))
		{
			on_mute_space_picked(id, NULL, self);
			return;
		}
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, name,
		                                               lattice_app_get_space_muted(self->app, id)
		                                               ? "muted on this device" : "notifies", id));
	}
	if (choices->len == 0)
	{
		say(self, "No spaces");
		return;
	}
	lattice_minibuffer_read(self->minibuffer, "Mute or unmute space:", NULL, choices, NULL, NULL, NULL, TRUE,
	                        on_mute_space_picked, self, NULL);
}

/* smart-folder [NAME], and /folder [new QUERY | edit | delete | watch | NAME] */
static void
cmd_smart_folder(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	static const struct
	{
		const gchar     *word;
		LatticeCommandFunc func;
	} verbs[] = {
		{ "new", cmd_smart_folder_new },
		{ "edit", cmd_smart_folder_edit },
		{ "delete", cmd_smart_folder_delete },
		{ "watch", cmd_smart_folder_watch },
	};
	guint i;

	for (i = 0; argument != NULL && i < G_N_ELEMENTS(verbs); i++)
	{
		gsize len = strlen(verbs[i].word);

		if (strncmp(argument, verbs[i].word, len) == 0 && (argument[len] == '\0' || argument[len] == ' '))
		{
			const gchar *rest = argument + len;

			while (*rest == ' ')
				rest++;
			verbs[i].func(self, rest, user_data);
			return;
		}
	}
	pick_folder(self, "Smart folder:", argument, open_folder_next);
}

/* The slash command a search command stands for, run after the composer
 * finished with the line (the minibuffer then takes the keyboard). */
typedef struct
{
	LatticeCommands *self;
	gchar           *line;
} SlashLater;

static gboolean
run_slash_later(
	gpointer data
){
	SlashLater *later = data;

	lattice_commands_run(later->self, later->line);
	g_object_unref(later->self);
	g_free(later->line);
	g_free(later);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_commands_run_slash:
 * @self: a #LatticeCommands
 * @command: a slash command's name, without the slash
 * @argument: (nullable): what followed it
 *
 * Runs the search slash commands as their key commands: `/search` is
 * search-room, `/searchall` search-all, `/find` find-attachments,
 * `/query` query and `/folder` smart-folder (`/folder new QUERY`, `/folder
 * watch NAME`, ...), each with the argument as its starting text.  The
 * frontends call it from their room-command handler.
 *
 * Returns: whether @command was one of them
 */
gboolean
lattice_commands_run_slash(
	LatticeCommands *self,
	const gchar     *command,
	const gchar     *argument
){
	static const struct
	{
		const gchar *slash;
		const gchar *command;
	} map[] = {
		{ "search", "search-room" }, { "searchall", "search-all" }, { "find", "find-attachments" }, { "query", "query" },
		{ "folder", "smart-folder" },
	};
	SlashLater *later;
	guint i;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	if (lattice_commands_ai_run_slash_internal(self, command, argument))
		return TRUE;
	for (i = 0; i < G_N_ELEMENTS(map); i++)
	{
		if (g_strcmp0(command, map[i].slash) != 0)
			continue;
		later = g_new0(SlashLater, 1);
		later->self = g_object_ref(self);
		later->line = argument != NULL && *argument != '\0' ? g_strconcat(map[i].command, " ", argument, NULL)
		                                                    : g_strdup(map[i].command);
		g_idle_add(run_slash_later, later);
		return TRUE;
	}
	return FALSE;
}

/* ── the registry ────────────────────────────────────────────────────── */

/**
 * lattice_commands_new:
 * @app: the application (weak)
 * @minibuffer: the window's minibuffer
 * @keymap: the keymap (describe-bindings, M-x's keys)
 *
 * Returns: (transfer full): a registry with the library's commands
 */
LatticeCommands *
lattice_commands_new(
	LatticeApp        *app,
	LatticeMinibuffer *minibuffer,
	LatticeKeymap     *keymap
){
	LatticeCommands *self;

	g_return_val_if_fail(LATTICE_IS_MINIBUFFER(minibuffer), NULL);
	g_return_val_if_fail(LATTICE_IS_KEYMAP(keymap), NULL);
	self = g_object_new(LATTICE_TYPE_COMMANDS, NULL);
	self->app = app;
	if (app != NULL)
		g_object_add_weak_pointer(G_OBJECT(app), (gpointer *)&self->app);
	self->minibuffer = g_object_ref(minibuffer);
	self->keymap = g_object_ref(keymap);
	lattice_commands_register(self, "execute-command", "Run a command by name (M-x)", cmd_execute, NULL, NULL);
	lattice_commands_register(self, "find-file", "Attach a file to the open room", cmd_find_file, NULL, NULL);
	lattice_commands_register(self, "attach-file", "Attach a file to the open room", cmd_find_file, NULL, NULL);
	lattice_commands_register(self, "switch-room", "Switch to another room", cmd_switch_room, NULL, NULL);
	lattice_commands_register(self, "save", "Save the chat history or an attachment", cmd_save, NULL, NULL);
	lattice_commands_register(self, "describe-bindings", "List every key and what it does", cmd_describe_bindings,
	                          NULL, NULL);
	lattice_commands_register(self, "next-theme", "Switch to the next theme", cmd_next_theme, NULL, NULL);
	lattice_commands_register(self, "mark-all-read", "Mark every room read", cmd_mark_all_read, NULL, NULL);
	lattice_commands_register(self, "add-emoji", "Make a custom emoji of a picture, for everyone in the room",
	                          cmd_add_emoji, NULL, NULL);
	lattice_commands_register(self, "remove-emoji", "Remove a custom emoji of yours or of the room",
	                          cmd_remove_emoji, NULL, NULL);
	lattice_commands_register(self, "share-emoji", "Give your own custom emoji to everyone in this room",
	                          cmd_share_emoji, NULL, NULL);
	lattice_commands_register(self, "clean-up-emoji", "Remove your copies of custom emoji this room has, too",
	                          cmd_clean_up_emoji, NULL, NULL);
	lattice_commands_register(self, "mute-room", "Mute a room's notifications on this device, or let them through",
	                          cmd_mute_room, NULL, NULL);
	lattice_commands_register(self, "room-address", "Add, remove or publish an address of this room",
	                          cmd_room_address, NULL, NULL);
	lattice_commands_register(self, "toggle-room-media", "Hide this room's pictures until clicked, or show them",
	                          cmd_toggle_room_media, NULL, NULL);
	lattice_commands_register(self, "mute-space", "Mute a space's notifications on this device, or let them through",
	                          cmd_mute_space, NULL, NULL);
	lattice_commands_register(self, "reply-last", "Reply to the newest message from someone else", cmd_reply_last,
	                          NULL, NULL);
	lattice_commands_register(self, "open-video", "Play one of the room's video links in your video player",
	                          cmd_open_video, NULL, NULL);
	lattice_commands_register(self, "pinned-messages", "The room's pinned messages: choose one to see it",
	                          cmd_pinned_messages, NULL, NULL);
	lattice_commands_register(self, "pin-message", "Pin one of the room's messages", cmd_pin_message, NULL, NULL);
	lattice_commands_register(self, "unpin-message", "Unpin one of the room's pinned messages", cmd_unpin_message,
	                          NULL, NULL);
	lattice_commands_register(self, "message-actions",
	                          "A message, then what to do with it: react, reply, thread, edit, pin, forward, share, "
	                          "copy as, source, report, remove", cmd_message_actions, NULL, NULL);
	lattice_commands_register(self, "edit-last", "Edit your newest message", cmd_edit_last, NULL, NULL);
	lattice_commands_register(self, "sticker-picker", "Send a sticker: choose one of the room's by name",
	                          cmd_sticker_picker, NULL, NULL);
	lattice_commands_register(self, "keyboard-quit", "Cancel", cmd_keyboard_quit, NULL, NULL);
	lattice_commands_register(self, "search-room", "Search the open room's messages (every room's with none open)", cmd_search_room, NULL, NULL);
	lattice_commands_register(self, "search-all", "Search the messages of every room", cmd_search_all, NULL, NULL);
	lattice_commands_register(self, "find-attachments", "Find images, files, audio and video", cmd_find_attachments,
	                          NULL, NULL);
	lattice_commands_register(self, "query", "Open the query pane (LQL)", cmd_query, NULL, NULL);
	lattice_commands_register(self, "saved-queries", "Run a saved query (search.saved)", cmd_saved_queries, NULL,
	                          NULL);
	lattice_commands_register(self, "scheduled-messages", "Messages waiting to be sent later: send now, edit, cancel",
	                          cmd_scheduled_messages, NULL, NULL);
	lattice_commands_register(self, "query-history", "Run a past query again", cmd_query_history, NULL, NULL);
	lattice_commands_register(self, "reindex-room", "Rebuild the open room's search index", cmd_reindex_room, NULL,
	                          NULL);
	lattice_commands_register(self, "backfill-room", "Fetch older history of the open room for search (days)",
	                          cmd_backfill_room, NULL, NULL);
	lattice_commands_register(self, "smart-folder", "Open a smart folder (a saved query in the room list)",
	                          cmd_smart_folder, NULL, NULL);
	lattice_commands_register(self, "smart-folder-new", "Make a smart folder from a query", cmd_smart_folder_new,
	                          NULL, NULL);
	lattice_commands_register(self, "smart-folder-edit", "Rename a smart folder or change its query",
	                          cmd_smart_folder_edit, NULL, NULL);
	lattice_commands_register(self, "smart-folder-delete", "Delete a smart folder", cmd_smart_folder_delete, NULL,
	                          NULL);
	lattice_commands_register(self, "smart-folder-watch", "Notify of a smart folder's new matches (on, quiet, off)",
	                          cmd_smart_folder_watch, NULL, NULL);
	lattice_commands_register_ai_internal(self);
	return self;
}

/*
 * The commands a headless LatticeCommands runs: each one does its work
 * from its argument and the open room alone, never through a minibuffer
 * prompt, a file chooser or anything else a person must answer.  A new
 * entry must stay that way (test-commands /commands/headless).
 */
static const gchar *const headless_commands[] = {
	"next-theme",
	"mark-all-read",
	"reindex-room",
	"backfill-room",
	"keyboard-quit",
	"query",
	NULL
};

/**
 * lattice_commands_new_headless:
 * @app: (nullable): the app the commands act on
 *
 * Commands for a frontend that has no minibuffer to show (the web
 * frontend, a widget's action): the same registry as
 * lattice_commands_new(), with a minibuffer and keymap of its own that
 * nobody draws.  lattice_commands_run_headless() runs only the commands
 * that never prompt (lattice_commands_is_prompt_free()); what a command
 * says is left in lattice_minibuffer_get_message() of
 * lattice_commands_get_minibuffer().  Toolkit-free.
 *
 * |[<!-- language="C" -->
 * g_autoptr(LatticeCommands) commands = lattice_commands_new_headless (app);
 * g_autoptr(GError) error = NULL;
 *
 * if (!lattice_commands_run_headless (commands, "mark-all-read", &error))
 *   g_print ("%s\n", error->message);
 * ]|
 *
 * Returns: (transfer full): the commands
 */
LatticeCommands *
lattice_commands_new_headless(
	LatticeApp *app
){
	g_autoptr(LatticeMinibuffer) minibuffer = lattice_minibuffer_new();
	g_autoptr(LatticeKeymap) keymap = lattice_keymap_new(LATTICE_KEYMAP_PROFILE_EMACS);
	LatticeCommands *self;

	self = lattice_commands_new(app, minibuffer, keymap);
	self->headless = TRUE;
	return self;
}

/**
 * lattice_commands_get_headless:
 * @self: a #LatticeCommands
 *
 * Returns: whether @self came from lattice_commands_new_headless()
 */
gboolean
lattice_commands_get_headless(
	LatticeCommands *self
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	return self->headless;
}

/**
 * lattice_commands_is_prompt_free:
 * @line: a command line ("name" or "name argument")
 *
 * Whether the command @line names does its work without asking anything
 * (no minibuffer prompt, no file chooser): the allowlist a headless
 * frontend may run.  Plugin commands and every command that prompts are
 * not on it.
 *
 * Returns: %TRUE for a prompt-free built-in command
 */
gboolean
lattice_commands_is_prompt_free(
	const gchar *line
){
	g_autofree gchar *name = NULL;
	const gchar *space;

	if (line == NULL)
		return FALSE;
	while (*line == ' ')
		line++;
	space = strchr(line, ' ');
	name = space != NULL ? g_strndup(line, (gsize)(space - line)) : g_strdup(line);
	return g_strv_contains(headless_commands, name);
}

/**
 * lattice_commands_run_headless:
 * @self: commands from lattice_commands_new_headless()
 * @line: "name" or "name argument"
 * @error: return location for a #GError
 *
 * Runs @line when it is prompt-free (lattice_commands_is_prompt_free())
 * and registered.  A command that would prompt is refused with
 * %LATTICE_ERROR_NOT_SUPPORTED, the message saying to open it in the
 * desktop or terminal app; nothing runs then.
 *
 * Returns: %TRUE if the command ran
 */
gboolean
lattice_commands_run_headless(
	LatticeCommands  *self,
	const gchar      *line,
	GError          **error
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	if (line == NULL || !g_utf8_validate(line, -1, NULL) || !lattice_commands_is_prompt_free(line))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "That command asks questions: open this in the desktop (GTK) or terminal app");
		return FALSE;
	}
	if (!lattice_commands_run(self, line))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "That command is not available here");
		return FALSE;
	}
	return TRUE;
}

/**
 * lattice_commands_register:
 * @self: a #LatticeCommands
 * @name: the command's name ("send-message"); one already registered
 *   is replaced
 * @description: what it does, for M-x
 * @func: (scope notified) (closure user_data): runs it
 * @user_data: (nullable): for @func
 * @destroy: (nullable): frees @user_data
 */
void
lattice_commands_register(
	LatticeCommands    *self,
	const gchar        *name,
	const gchar        *description,
	LatticeCommandFunc  func,
	gpointer            user_data,
	GDestroyNotify      destroy
){
	Command *c;

	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	g_return_if_fail(name != NULL && func != NULL);
	c = g_new0(Command, 1);
	c->name = g_strdup(name);
	c->description = g_strdup(description != NULL ? description : "");
	c->func = func;
	c->data = user_data;
	c->destroy = destroy;
	g_hash_table_replace(self->commands, c->name, c);
}

/**
 * lattice_commands_has:
 * @self: a #LatticeCommands
 * @name: a command's name
 *
 * Returns: whether @name is registered
 */
gboolean
lattice_commands_has(
	LatticeCommands *self,
	const gchar     *name
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	return name != NULL && g_hash_table_contains(self->commands, name);
}

/**
 * lattice_commands_run:
 * @self: a #LatticeCommands
 * @line: a command's name, optionally followed by a space and its
 *   argument ("switch-room", "save chat")
 *
 * Runs the command; an unknown one says so in the minibuffer.
 *
 * Returns: whether a command ran
 */
gboolean
lattice_commands_run(
	LatticeCommands *self,
	const gchar     *line
){
	g_autofree gchar *name = NULL;
	const gchar *argument = NULL;
	const gchar *space;
	Command *c;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	if (line == NULL)
		return FALSE;
	while (*line == ' ')
		line++;
	space = strchr(line, ' ');
	name = space != NULL ? g_strndup(line, (gsize)(space - line)) : g_strdup(line);
	if (space != NULL)
	{
		argument = space + 1;
		while (*argument == ' ')
			argument++;
		if (*argument == '\0')
			argument = NULL;
	}
	c = g_hash_table_lookup(self->commands, name);
	if (c == NULL)
	{
		g_autofree gchar *text = g_strdup_printf("%s is not available here", name);

		say(self, text);
		return FALSE;
	}
	c->func(self, argument, c->data);
	return TRUE;
}

static gint
compare_candidates(
	gconstpointer a,
	gconstpointer b
){
	return g_strcmp0(lattice_candidate_get_label(*(LatticeCandidate * const *)a),
	                 lattice_candidate_get_label(*(LatticeCandidate * const *)b));
}

/* A command and how well it goes with a query. */
typedef struct
{
	Command *command;
	gchar   *keys;
	guint    found;
	guint    score;
} KeyHit;

static void
key_hit_clear(
	gpointer data
){
	g_free(((KeyHit *)data)->keys);
}

static gint
compare_key_hits(
	gconstpointer a,
	gconstpointer b
){
	const KeyHit *x = a;
	const KeyHit *y = b;

	if (x->score != y->score)
		return x->score > y->score ? -1 : 1;
	return strcmp(x->command->name, y->command->name);
}

/**
 * lattice_commands_search_keys:
 * @self: a #LatticeCommands
 * @query: what somebody looks for, in their own words, or a key ("C-f", "Ctrl+F")
 *
 * The keys in force that go with @query, the best first, as
 * lattice_config_schema_search() finds options: a settings page shows them
 * beside those.
 *
 * Returns: (transfer full) (element-type LatticeCandidate): per command its
 *   description as the label, its name as the detail and a key as the value
 */
GPtrArray *
lattice_commands_search_keys(
	LatticeCommands *self,
	const gchar     *query
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_auto(GStrv) words = NULL;
	g_autoptr(GArray) hits = NULL;
	GHashTableIter iter;
	gpointer value;
	guint most = 0;
	guint i;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), out);
	words = lattice_search_words_internal(query);
	hits = g_array_new(FALSE, FALSE, sizeof(KeyHit));
	g_array_set_clear_func(hits, key_hit_clear);
	g_hash_table_iter_init(&iter, self->commands);
	while (words[0] != NULL && g_hash_table_iter_next(&iter, NULL, &value))
	{
		KeyHit hit = { value, NULL, 0, 0 };
		g_autofree gchar *shown = NULL;

		hit.keys = lattice_keymap_where_is(self->keymap, hit.command->name);
		if (hit.keys == NULL)
			continue;
		shown = lattice_key_sequence_describe(hit.keys);
		hit.score = lattice_search_score_internal(words, hit.command->description, hit.command->name, shown, &hit.found);
		/* the key itself, in either spelling */
		if (g_ascii_strcasecmp(hit.keys, query) == 0 || g_ascii_strcasecmp(shown, query) == 0)
		{
			hit.found = g_strv_length(words);
			hit.score += 1000;
		}
		if (hit.score == 0)
		{
			g_free(hit.keys);
			continue;
		}
		most = MAX(most, hit.found);
		g_array_append_val(hits, hit);
	}
	g_array_sort(hits, compare_key_hits);
	for (i = 0; i < hits->len; i++)
	{
		const KeyHit *hit = &g_array_index(hits, KeyHit, i);

		if (hit->found == most)
			g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_COMMAND, hit->command->description,
			                                           hit->command->name, hit->keys));
	}
	return out;
}

/**
 * lattice_commands_list:
 * @self: a #LatticeCommands
 *
 * Every command for M-x: the label its name, the detail its description
 * and the keys that run it ("Attach a file ... (C-x C-f)").
 *
 * Returns: (transfer full) (element-type LatticeCandidate): the
 *   commands, by name
 */
GPtrArray *
lattice_commands_list(
	LatticeCommands *self
){
	GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	GHashTableIter iter;
	gpointer value;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), out);
	g_hash_table_iter_init(&iter, self->commands);
	while (g_hash_table_iter_next(&iter, NULL, &value))
	{
		Command *c = value;
		g_autofree gchar *keys = lattice_keymap_where_is(self->keymap, c->name);
		g_autofree gchar *detail = keys != NULL ? g_strdup_printf("%s (%s)", c->description, keys)
		                                        : g_strdup(c->description);

		g_ptr_array_add(out, lattice_candidate_new(LATTICE_CANDIDATE_COMMAND, c->name, detail, c->name));
	}
	g_ptr_array_sort(out, compare_candidates);
	return out;
}

/**
 * lattice_commands_set_room_id:
 * @self: a #LatticeCommands
 * @room_id: (nullable): the room the frontend shows
 */
void
lattice_commands_set_room_id(
	LatticeCommands *self,
	const gchar     *room_id
){
	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	g_free(self->room_id);
	self->room_id = g_strdup(room_id);
}

/**
 * lattice_commands_get_room_id:
 * @self: a #LatticeCommands
 *
 * Returns: (nullable): the room the commands act on
 */
const gchar *
lattice_commands_get_room_id(
	LatticeCommands *self
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), NULL);
	return self->room_id;
}

/**
 * lattice_commands_get_minibuffer:
 * @self: a #LatticeCommands
 *
 * Returns: (transfer none): the minibuffer
 */
LatticeMinibuffer *
lattice_commands_get_minibuffer(
	LatticeCommands *self
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), NULL);
	return self->minibuffer;
}

/**
 * lattice_commands_get_keymap:
 * @self: a #LatticeCommands
 *
 * Returns: (transfer none): the keymap
 */
LatticeKeymap *
lattice_commands_get_keymap(
	LatticeCommands *self
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), NULL);
	return self->keymap;
}

/**
 * lattice_commands_get_searching:
 * @self: a #LatticeCommands
 *
 * Whether a search prompt (C-c s, C-c S, find attachments) still owes
 * results for what was typed: its debounce is pending or its query runs.
 * Lets a frontend (and its smoke test) wait for the results instead of
 * guessing how long a search takes.
 *
 * Returns: %TRUE while a search's results are still to come
 */
gboolean
lattice_commands_get_searching(
	LatticeCommands *self
){
	Search *search;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	search = self->search;
	return search != NULL && (search->debounce_id != 0 || search->running);
}

/**
 * lattice_commands_get_search_reach:
 * @self: a #LatticeCommands
 *
 * How far back the open search prompt reaches, and its fetch of older
 * messages.
 *
 * Returns: (transfer none) (nullable): the reach, or %NULL without an
 *   open search of one room
 */
LatticeSearchReach *
lattice_commands_get_search_reach(
	LatticeCommands *self
){
	Search *search;

	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), NULL);
	search = self->search;
	return search != NULL ? search->reach : NULL;
}

/* ── for lattice-commands-ai.c ───────────────────────────────────────── */

LatticeApp *
lattice_commands_get_app_internal(
	LatticeCommands *self
){
	return self->app;
}

void
lattice_commands_say_internal(
	LatticeCommands *self,
	const gchar     *text
){
	say(self, text);
}

gboolean
lattice_commands_emit_ai_confirm_internal(
	LatticeCommands       *self,
	LatticeAiConfirmation *confirmation
){
	gboolean handled = FALSE;

	g_signal_emit(self, signals[SIGNAL_AI_CONFIRM], 0, confirmation, &handled);
	return handled;
}

gboolean
lattice_commands_emit_ai_result_internal(
	LatticeCommands *self,
	LatticeAiResult *result
){
	gboolean handled = FALSE;

	g_signal_emit(self, signals[SIGNAL_AI_RESULT], 0, result, &handled);
	return handled;
}

void
lattice_commands_emit_show_text_internal(
	LatticeCommands *self,
	const gchar     *title,
	const gchar     *text
){
	g_signal_emit(self, signals[SIGNAL_SHOW_TEXT], 0, title, text);
}

void
lattice_commands_emit_open_query_internal(
	LatticeCommands *self,
	const gchar     *query
){
	g_signal_emit(self, signals[SIGNAL_OPEN_QUERY], 0, query);
}

gboolean
lattice_commands_emit_propose_query_internal(
	LatticeCommands *self,
	const gchar     *query
){
	gboolean handled = FALSE;

	g_signal_emit(self, signals[SIGNAL_PROPOSE_QUERY], 0, query, &handled);
	return handled;
}

GPtrArray *
lattice_commands_recent_messages_internal(
	LatticeCommands *self,
	guint            max
){
	return recent_message_choices(self, max);
}

void
lattice_commands_emit_ai_started_internal(
	LatticeCommands  *self,
	LatticeAiRequest *request,
	const gchar      *destination
){
	g_signal_emit(self, signals[SIGNAL_AI_STARTED], 0, request, destination);
}

void
lattice_commands_emit_ai_delta_internal(
	LatticeCommands *self,
	const gchar     *text
){
	g_signal_emit(self, signals[SIGNAL_AI_DELTA], 0, text);
}

void
lattice_commands_emit_ai_failed_internal(
	LatticeCommands *self,
	const gchar     *message
){
	g_signal_emit(self, signals[SIGNAL_AI_FAILED], 0, message);
}
