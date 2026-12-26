/* lattice-commands-ai.c - the AI commands, shared by every frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Commands (M-x, keys, slash commands, message actions) that run
 * LatticeAi requests:
 *
 *   ai-summarize        a message, or the whole thread it is in
 *   ai-summarize-range  the open room over a time range
 *   ai-catch-up         what did I miss: every room with unread messages
 *   ai-rephrase         the draft (frontends call it with the draft)
 *   ai-media-summary    an audio or video message, a video link, a file
 *   ai-ask              a question about your history, as an LQL query
 *   ai-action-items     to-dos and dates in a message or thread
 *   ai-describe-image   an image message, or a file
 *   ai-call-notes       notes from a recording
 *
 * The answer goes to the frontend through LatticeCommands::ai-result (a
 * pane, an overlay), an ask-history query to the query pane.  When a
 * request needs the user's agreement, LatticeCommands::ai-confirm lets the
 * frontend show its dialogs; it answers with lattice_commands_ai_answer()
 * and the request runs again.  Unhandled, both fall back to the minibuffer
 * and ::show-text, so every frontend works before it draws anything.
 *
 * One request runs at a time per window; C-g (keyboard-quit) stops it.
 */

#include "lattice.h"
#include "keys/lattice-commands-private.h"

#include <stdio.h>
#include <string.h>

/* ── per-window state ────────────────────────────────────────────────── */

typedef struct
{
	GCancellable          *running;   /* the request in flight */
	LatticeAiRequest      *pending;   /* waiting for the user's agreement */
	LatticeAiConfirmation *confirm;
	LatticeAiRequest      *current;   /* the request whose pieces ::ai-delta passes on */
	gboolean               listening; /* connected to LatticeAi::delta */
	guint                  run;       /* counts the runs: which one is the latest */
} AiState;

static void
ai_state_free(
	gpointer data
){
	AiState *state = data;

	if (state->running != NULL)
		g_cancellable_cancel(state->running);
	g_clear_object(&state->running);
	g_clear_pointer(&state->pending, lattice_ai_request_unref);
	g_clear_pointer(&state->confirm, lattice_ai_confirmation_unref);
	g_clear_pointer(&state->current, lattice_ai_request_unref);
	g_free(state);
}

static AiState *
ai_state(
	LatticeCommands *self
){
	AiState *state = g_object_get_data(G_OBJECT(self), "lattice-ai-state");

	if (state == NULL)
	{
		state = g_new0(AiState, 1);
		g_object_set_data_full(G_OBJECT(self), "lattice-ai-state", state, ai_state_free);
	}
	return state;
}

static void
say(
	LatticeCommands *self,
	const gchar     *text
){
	lattice_commands_say_internal(self, text);
}

static LatticeAi *
ai_of(
	LatticeCommands *self
){
	LatticeApp *app = lattice_commands_get_app_internal(self);

	return app != NULL ? lattice_app_get_ai(app) : NULL;
}

/* whether the room is encrypted (an unknown one counts as encrypted) */
static gboolean
room_encrypted(
	LatticeCommands *self,
	const gchar     *room_id
){
	LatticeApp *app = lattice_commands_get_app_internal(self);
	LatticeRoom *room = app != NULL && room_id != NULL ? lattice_app_get_room(app, room_id) : NULL;

	return room == NULL || lattice_room_get_encrypted(room);
}

/* ── running a request ───────────────────────────────────────────────── */

typedef struct
{
	LatticeCommands  *self;
	LatticeAiRequest *request;
	guint             run;       /* AiState:run when it started */
} Running;

static void
running_free(
	Running *r
){
	g_object_unref(r->self);
	lattice_ai_request_unref(r->request);
	g_free(r);
}

static void ask_confirmation(LatticeCommands *self);

/* the answer as one text, for a frontend that shows only text */
static gchar *
result_text(
	LatticeAiResult *result
){
	g_autofree gchar *source = lattice_ai_result_describe_source(result);
	GString *out = g_string_new(lattice_ai_result_get_text(result));

	g_string_append_printf(out, "\n\n\xe2\x80\x94 %s", source);
	if (lattice_ai_result_get_notice(result) != NULL)
		g_string_append_printf(out, "\n%s", lattice_ai_result_get_notice(result));
	if (lattice_ai_result_get_transcript(result) != NULL)
		g_string_append_printf(out, "\n\nTranscript:\n%s", lattice_ai_result_get_transcript(result));
	return g_string_free(out, FALSE);
}

static void
on_request_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Running *r = data;
	LatticeCommands *self = r->self;
	AiState *state = ai_state(self);
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) answer = lattice_ai_run_finish(LATTICE_AI(source), result, &error);

	/* another request took this one's place (and cancelled it): what runs
	 * now, and what the frontend shows of it, is that one's */
	if (r->run != state->run)
	{
		running_free(r);
		return;
	}
	g_clear_object(&state->running);
	g_clear_pointer(&state->current, lattice_ai_request_unref);
	if (answer == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			g_clear_pointer(&state->pending, lattice_ai_request_unref);
			g_clear_pointer(&state->confirm, lattice_ai_confirmation_unref);
			state->pending = lattice_ai_request_ref(r->request);
			state->confirm = lattice_ai_get_pending_confirmation(LATTICE_AI(source), r->request);
			if (state->confirm != NULL)
				ask_confirmation(self);
		}
		else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		{
			g_autofree gchar *text = g_strdup_printf("AI: %s", error->message);

			say(self, text);
			lattice_commands_emit_ai_failed_internal(self, error->message);
		}
		else
			lattice_commands_emit_ai_failed_internal(self, "");
		running_free(r);
		return;
	}

	if (lattice_ai_result_get_feature(answer) == LATTICE_AI_FEATURE_ASK_HISTORY &&
	    lattice_ai_result_get_lql(answer) != NULL)
	{
		/* a query to read and run, never run for the user; the frontend that
		 * waits for an answer in words hears that there is none */
		lattice_commands_emit_ai_failed_internal(self, "It wrote a query: check it, then run it");
		if (!lattice_commands_emit_propose_query_internal(self, lattice_ai_result_get_lql(answer)))
			lattice_commands_emit_show_text_internal(self, "Query", lattice_ai_result_get_lql(answer));
		say(self, "AI wrote a query: check it, then run it");
	}
	else if (!lattice_commands_emit_ai_result_internal(self, answer))
	{
		g_autofree gchar *text = result_text(answer);

		lattice_commands_emit_show_text_internal(self, lattice_ai_feature_get_label(
			lattice_ai_result_get_feature(answer)), text);
	}
	else
		say(self, "");
	running_free(r);
}

/* LatticeAi::delta: a piece of this window's running request */
static void
on_ai_delta(
	LatticeAi        *ai,
	LatticeAiRequest *request,
	const gchar      *text,
	gpointer          user_data
){
	LatticeCommands *self = user_data;
	AiState *state = ai_state(self);

	(void)ai;
	if (state->current == request)
		lattice_commands_emit_ai_delta_internal(self, text);
}

/*
 * run_request:
 *
 * Runs @request (refused at once, with the reason, when AI is off or the
 * feature not allowed here), replacing one already running.
 */
static void
run_request(
	LatticeCommands  *self,
	LatticeAiRequest *request
){
	LatticeAi *ai = ai_of(self);
	AiState *state = ai_state(self);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *where = NULL;
	g_autofree gchar *text = NULL;
	Running *r;
	gboolean encrypted;

	if (ai == NULL)
		return;
	if (!lattice_ai_check(ai, request, &error) &&
	    !g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		text = g_strdup_printf("AI: %s", error->message);
		say(self, text);
		return;
	}
	if (state->running != NULL)
		g_cancellable_cancel(state->running);
	g_clear_object(&state->running);
	state->running = g_cancellable_new();

	encrypted = lattice_ai_request_get_room_id(request) != NULL &&
	            room_encrypted(self, lattice_ai_request_get_room_id(request));
	where = lattice_ai_describe_destination(ai, lattice_ai_request_get_feature(request), encrypted);
	text = g_strdup_printf("%s\xe2\x80\xa6 (%s; C-g stops)", lattice_ai_feature_get_label(
	                       lattice_ai_request_get_feature(request)), where);
	say(self, text);

	r = g_new0(Running, 1);
	r->self = g_object_ref(self);
	r->request = lattice_ai_request_ref(request);
	r->run = ++state->run;

	/* the answer's pieces, for this window, of this request only */
	if (!state->listening)
	{
		g_signal_connect_object(ai, "delta", G_CALLBACK(on_ai_delta), self, 0);
		state->listening = TRUE;
	}
	g_clear_pointer(&state->current, lattice_ai_request_unref);
	state->current = lattice_ai_request_ref(request);
	lattice_commands_emit_ai_started_internal(self, request, where);
	lattice_ai_run_async(ai, request, state->running, on_request_done, r);
}

/* ── confirming ──────────────────────────────────────────────────────── */

static void ask_step(LatticeCommands *self, guint step);

typedef struct
{
	LatticeCommands *self;
	guint            step;
} Step;

static void
step_free(
	gpointer data
){
	Step *s = data;

	g_object_unref(s->self);
	g_free(s);
}

static void
on_step_answered(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Step *s = user_data;
	AiState *state = ai_state(s->self);

	(void)candidate;
	if (g_strcmp0(value, "accept") != 0)
	{
		lattice_commands_ai_answer(s->self, FALSE);
		return;
	}
	if (state->confirm != NULL && s->step + 1 < lattice_ai_confirmation_get_n_steps(state->confirm))
	{
		ask_step(s->self, s->step + 1);
		return;
	}
	lattice_commands_ai_answer(s->self, TRUE);
}

/* the minibuffer's way of asking one step: Cancel first, so RET declines */
static void
ask_step(
	LatticeCommands *self,
	guint            step
){
	AiState *state = ai_state(self);
	GPtrArray *choices;
	Step *s;

	choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Cancel", "send nothing", "cancel"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN,
	                                               lattice_ai_confirmation_get_accept_label(state->confirm, step),
	                                               lattice_ai_confirmation_get_body(state->confirm, step), "accept"));
	s = g_new0(Step, 1);
	s->self = g_object_ref(self);
	s->step = step;
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self),
	                        lattice_ai_confirmation_get_heading(state->confirm, step), NULL, choices,
	                        NULL, NULL, NULL, TRUE, on_step_answered, s, step_free);
	g_ptr_array_unref(choices);
}

static void
ask_confirmation(
	LatticeCommands *self
){
	AiState *state = ai_state(self);

	if (!lattice_commands_emit_ai_confirm_internal(self, state->confirm))
		ask_step(self, 0);
}

/**
 * lattice_commands_ai_answer:
 * @self: a #LatticeCommands
 * @accepted: %TRUE when every step of the confirmation was accepted
 *
 * The frontend's answer to #LatticeCommands::ai-confirm.  Accepted, the
 * agreement is recorded in ai.confirmed, the config saved, and the
 * request that needed it runs again; declined, nothing is sent.
 */
void
lattice_commands_ai_answer(
	LatticeCommands *self,
	gboolean         accepted
){
	AiState *state;
	g_autoptr(LatticeAiRequest) request = NULL;
	g_autoptr(LatticeAiConfirmation) confirm = NULL;
	LatticeApp *app;

	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	state = ai_state(self);
	request = g_steal_pointer(&state->pending);
	confirm = g_steal_pointer(&state->confirm);
	if (request == NULL || confirm == NULL)
		return;
	if (!accepted)
	{
		say(self, "Nothing was sent");
		lattice_commands_emit_ai_failed_internal(self, "Nothing was sent.");
		return;
	}
	app = lattice_commands_get_app_internal(self);
	if (app == NULL)
		return;
	lattice_ai_confirmation_accept(confirm, lattice_app_get_config(app));
	lattice_config_save_in_background(lattice_app_get_config(app));
	run_request(self, request);
}

/**
 * lattice_commands_ai_stop:
 * @self: a #LatticeCommands
 *
 * Stops the running AI request (the Stop of an answer pane; C-g does the
 * same).  ::ai-failed follows with an empty message.
 *
 * Returns: whether one was running
 */
gboolean
lattice_commands_ai_stop(
	LatticeCommands *self
){
	g_return_val_if_fail(LATTICE_IS_COMMANDS(self), FALSE);
	return lattice_commands_ai_cancel_internal(self);
}

/**
 * lattice_commands_ai_cancel_internal: (skip)
 *
 * Stops a running request.  Returns whether one was running.
 */
gboolean
lattice_commands_ai_cancel_internal(
	LatticeCommands *self
){
	AiState *state = g_object_get_data(G_OBJECT(self), "lattice-ai-state");

	if (state == NULL || state->running == NULL)
		return FALSE;
	g_cancellable_cancel(state->running);
	g_clear_object(&state->running);
	return TRUE;
}

/* ── requests for a message ──────────────────────────────────────────── */

static void
run_for_message(
	LatticeCommands  *self,
	LatticeAiFeature  feature,
	const gchar      *room_id,
	const gchar      *event_id
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(feature);

	lattice_ai_request_set_room_id(request, room_id);
	lattice_ai_request_set_event_id(request, event_id);
	run_request(self, request);
}

typedef struct
{
	LatticeCommands  *self;
	LatticeAiFeature  feature;
	gchar            *room_id;
} Pick;

static void
pick_free(
	gpointer data
){
	Pick *p = data;

	g_object_unref(p->self);
	g_free(p->room_id);
	g_free(p);
}

static void
on_message_picked(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Pick *p = user_data;

	(void)candidate;
	if (value != NULL && *value == '$')
		run_for_message(p->self, p->feature, p->room_id, value);
}

/*
 * for_message:
 *
 * A message command: "$event" runs at once; nothing asks which of the
 * room's recent messages.
 */
static void
for_message(
	LatticeCommands  *self,
	LatticeAiFeature  feature,
	const gchar      *argument
){
	const gchar *room_id = lattice_commands_get_room_id(self);
	g_autoptr(GPtrArray) choices = NULL;
	Pick *p;
	g_autofree gchar *prompt = NULL;

	if (room_id == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	if (argument != NULL && argument[0] == '$')
	{
		run_for_message(self, feature, room_id, argument);
		return;
	}
	choices = lattice_commands_recent_messages_internal(self, 50);
	if (choices->len == 0)
	{
		say(self, "No messages here (loaded so far)");
		return;
	}
	p = g_new0(Pick, 1);
	p->self = g_object_ref(self);
	p->feature = feature;
	p->room_id = g_strdup(room_id);
	prompt = g_strdup_printf("%s which message:", lattice_ai_feature_get_label(feature));
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self), prompt, NULL, choices, NULL, NULL, NULL, TRUE,
	                        on_message_picked, p, pick_free);
}

static void
cmd_summarize(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	for_message(self, LATTICE_AI_FEATURE_SUMMARIZE, argument);
}

static void
cmd_action_items(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	for_message(self, LATTICE_AI_FEATURE_ACTION_ITEMS, argument);
}

/* a file path or a link instead of a message */
static gboolean
run_for_path_or_link(
	LatticeCommands  *self,
	LatticeAiFeature  feature,
	const gchar      *argument
){
	g_autoptr(LatticeAiRequest) request = NULL;

	if (argument == NULL || *argument == '\0' || argument[0] == '$')
		return FALSE;
	request = lattice_ai_request_new(feature);
	if (g_str_has_prefix(argument, "https://") || g_str_has_prefix(argument, "http://"))
		lattice_ai_request_set_link(request, argument);
	else if (feature == LATTICE_AI_FEATURE_DESCRIBE_IMAGE)
	{
		say(self, "Describe an image message, or one in the attach dialog");
		return TRUE;
	}
	else
	{
		g_autofree gchar *path = argument[0] == '~' ? g_build_filename(g_get_home_dir(), argument + 1, NULL)
		                                            : g_canonicalize_filename(argument, NULL);

		lattice_ai_request_set_file(request, path);
	}
	if (lattice_commands_get_room_id(self) != NULL)
		lattice_ai_request_set_encrypted(request, room_encrypted(self, lattice_commands_get_room_id(self)));
	run_request(self, request);
	return TRUE;
}

static void
cmd_media_summary(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (!run_for_path_or_link(self, LATTICE_AI_FEATURE_MEDIA_SUMMARY, argument))
		for_message(self, LATTICE_AI_FEATURE_MEDIA_SUMMARY, argument);
}

static void
cmd_describe_image(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (!run_for_path_or_link(self, LATTICE_AI_FEATURE_DESCRIBE_IMAGE, argument))
		for_message(self, LATTICE_AI_FEATURE_DESCRIBE_IMAGE, argument);
}

/* ── call notes: a recording ─────────────────────────────────────────── */

static void
on_recording_named(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (value != NULL && *value != '\0')
		run_for_path_or_link(user_data, LATTICE_AI_FEATURE_CALL_NOTES, value);
}

static void
cmd_call_notes(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (argument != NULL && *argument != '\0')
	{
		run_for_path_or_link(self, LATTICE_AI_FEATURE_CALL_NOTES, argument);
		return;
	}
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self), "Recording (full path):", NULL, NULL,
	                        NULL, NULL, NULL, FALSE, on_recording_named, g_object_ref(self), g_object_unref);
}

/* ── recording a call, for notes ─────────────────────────────────────── */

/*
 * ai-record-call: records the joined call's audio for call notes.  It
 * asks first (Cancel is the default) and tells the room with a notice;
 * when the notice cannot be sent the recording stops at once.  Run again
 * (or leave the call) to stop; then the notes are made from the file,
 * which is wiped with the request (lattice_ai_request_set_owned_dir()).
 */

#define RECORD_NOTICE_START \
	"\xf0\x9f\x94\xb4 Recording this call for private AI notes (lattice). " \
	"The audio stays on this device and is deleted once the notes are made."
#define RECORD_NOTICE_STOP "\xe2\x8f\xb9 Stopped recording this call."

/* the room's notice; FALSE when it could not be queued */
static gboolean
announce(
	LatticeCommands *self,
	const gchar     *room_id,
	const gchar     *text
){
	LatticeApp *app = lattice_commands_get_app_internal(self);
	LatticeChatController *chat = app != NULL ? lattice_app_get_chat_controller(app, room_id) : NULL;
	g_autoptr(GError) error = NULL;

	if (chat == NULL || !lattice_chat_controller_send_notice(chat, text, &error))
	{
		g_autofree gchar *line = g_strdup_printf("AI: could not tell the room: %s",
		                                         error != NULL ? error->message : "no room");
		say(self, line);
		return FALSE;
	}
	return TRUE;
}

static void
on_recording_finished(
	LatticeCall *call,
	const gchar *path,
	const gchar *message,
	gpointer     user_data
){
	LatticeCommands *self = user_data;
	const gchar *room_id = lattice_call_get_room_id(call);
	g_autoptr(LatticeAiRequest) request = NULL;
	g_autofree gchar *dir = NULL;

	g_signal_handlers_disconnect_by_func(call, on_recording_finished, self);
	announce(self, room_id, RECORD_NOTICE_STOP);
	if (path == NULL)
	{
		g_autofree gchar *line = g_strdup_printf("AI: the recording failed: %s",
		                                         message != NULL ? message : "unknown error");
		say(self, line);
		return;
	}
	/* the file is the request's now: wiped when the request goes */
	dir = lattice_call_take_recording_dir(call);
	request = lattice_ai_request_new(LATTICE_AI_FEATURE_CALL_NOTES);
	lattice_ai_request_set_room_id(request, room_id);
	lattice_ai_request_set_file(request, path);
	lattice_ai_request_set_owned_dir(request, dir);
	lattice_ai_request_set_encrypted(request, room_encrypted(self, room_id));
	run_request(self, request);
}

typedef struct
{
	LatticeCommands *self;
	LatticeCall     *call;
} Recording;

static void
recording_free(
	gpointer data
){
	Recording *r = data;

	g_object_unref(r->self);
	g_object_unref(r->call);
	g_free(r);
}

static void
on_recording_started(
	GObject      *source,
	GAsyncResult *result,
	gpointer      data
){
	Recording *r = data;
	g_autoptr(GError) error = NULL;

	if (!lattice_call_start_recording_finish(LATTICE_CALL(source), result, &error))
	{
		g_autofree gchar *line = g_strdup_printf("AI: cannot record: %s", error->message);

		say(r->self, line);
		recording_free(r);
		return;
	}
	/* nobody is recorded without the room being told */
	if (!announce(r->self, lattice_call_get_room_id(r->call), RECORD_NOTICE_START))
	{
		lattice_call_stop_recording(r->call);
		recording_free(r);
		return;
	}
	g_signal_connect_object(r->call, "recording-finished", G_CALLBACK(on_recording_finished), r->self, 0);
	say(r->self, "Recording the call (the room was told); M-x ai-record-call again stops it and makes notes");
	recording_free(r);
}

static void
on_record_answered(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Recording *r = user_data;
	Recording *start;

	(void)candidate;
	if (g_strcmp0(value, "record") != 0)
	{
		say(r->self, "Not recorded");
		return;
	}
	/* the prompt frees its own; the start keeps another */
	start = g_new0(Recording, 1);
	start->self = g_object_ref(r->self);
	start->call = g_object_ref(r->call);
	lattice_call_start_recording_async(start->call, NULL, on_recording_started, start);
}

static void
cmd_record_call(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeApp *app = lattice_commands_get_app_internal(self);
	LatticeAi *ai = ai_of(self);
	const gchar *room_id = lattice_commands_get_room_id(self);
	LatticeCall *call;
	GPtrArray *choices;
	Recording *r;

	(void)argument;
	(void)user_data;
	if (ai == NULL || app == NULL)
		return;
	if (room_id == NULL)
	{
		say(self, "Open the call's room first");
		return;
	}
	call = lattice_app_get_call(app, room_id);
	if (call == NULL || !lattice_call_get_joined(call))
	{
		say(self, "AI: join the call first");
		return;
	}
	if (lattice_call_get_recording(call))
	{
		say(self, "Stopping the recording\xe2\x80\xa6");
		lattice_call_stop_recording(call);
		return;
	}
	if (!lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_CALL_NOTES, room_id))
	{
		say(self, "AI: call notes are off for this kind of room (Preferences > AI > Features)");
		return;
	}
	/* Cancel first, so RET records nothing */
	choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Cancel", "record nothing", "cancel"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Record and tell the room",
	                                               "a notice is sent to the room now, and when it stops",
	                                               "record"));
	r = g_new0(Recording, 1);
	r->self = g_object_ref(self);
	r->call = g_object_ref(call);
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self),
	                        "Record this call for AI notes? Everyone is told. Recording people without their "
	                        "consent can be unlawful.", NULL, choices, NULL, NULL, NULL, TRUE,
	                        on_record_answered, r, recording_free);
	g_ptr_array_unref(choices);
}

/* ── a time range ────────────────────────────────────────────────────── */

/**
 * lattice_commands_ai_parse_since:
 * @text: "90m", "3h", "2d", "1w", "2026-12-01" or "2026-12-01 09:30"
 * @now_ms: the time now, in ms since the epoch
 * @since_ms: (out): the start of the range
 *
 * Reads the start of a range for ai-summarize-range: a duration back from
 * now, or a local date and time.
 *
 * Returns: %TRUE when @text was understood
 */
gboolean
lattice_commands_ai_parse_since(
	const gchar *text,
	gint64       now_ms,
	gint64      *since_ms
){
	g_autofree gchar *t = NULL;
	gchar *end = NULL;
	gint64 n;
	gint y, mo, d, h = 0, mi = 0;

	g_return_val_if_fail(since_ms != NULL, FALSE);
	if (text == NULL)
		return FALSE;
	t = g_strstrip(g_strdup(text));
	n = g_ascii_strtoll(t, &end, 10);
	if (end != t && n > 0 && end != NULL && end[0] != '\0' && end[1] == '\0')
	{
		gint64 unit;

		switch (end[0])
		{
			case 'm': unit = 60LL * 1000; break;
			case 'h': unit = 3600LL * 1000; break;
			case 'd': unit = 24LL * 3600 * 1000; break;
			case 'w': unit = 7LL * 24 * 3600 * 1000; break;
			default: return FALSE;
		}
		*since_ms = now_ms - n * unit;
		return TRUE;
	}
	if (sscanf(t, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) >= 3)
	{
		g_autoptr(GDateTime) when = g_date_time_new_local(y, mo, d, h, mi, 0);

		if (when == NULL)
			return FALSE;
		*since_ms = g_date_time_to_unix(when) * 1000;
		return *since_ms < now_ms;
	}
	return FALSE;
}

static void
run_range(
	LatticeCommands *self,
	gint64           since_ms
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_SUMMARIZE_RANGE);

	lattice_ai_request_set_room_id(request, lattice_commands_get_room_id(self));
	lattice_ai_request_set_range(request, since_ms, 0);
	run_request(self, request);
}

static void
on_since_typed(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	gint64 since = 0;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	if (!lattice_commands_ai_parse_since(value, g_get_real_time() / 1000, &since))
	{
		say(self, "Write a time back (90m, 3h, 2d, 1w) or a date (2026-12-01 09:30)");
		return;
	}
	run_range(self, since);
}

/* the time of the room's fully-read marker, or 0 */
static gint64
since_last_read(
	LatticeCommands *self
){
	LatticeApp *app = lattice_commands_get_app_internal(self);
	LatticeTimelineModel *timeline = app != NULL ? lattice_app_get_timeline(app, lattice_commands_get_room_id(self)) : NULL;
	const gchar *marker = timeline != NULL ? lattice_timeline_model_get_fully_read(timeline) : NULL;
	LatticeTimelineItem *item = marker != NULL ? lattice_timeline_model_lookup(timeline, marker, NULL) : NULL;

	return item != NULL ? lattice_timeline_item_get_timestamp(item) + 1 : 0;
}

static void
on_range_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	LatticeCommands *self = user_data;
	gint64 now = g_get_real_time() / 1000;
	gint64 since = 0;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	if (g_strcmp0(value, "read") == 0)
	{
		since = since_last_read(self);
		if (since == 0)
		{
			say(self, "No read marker in this room yet");
			return;
		}
		run_range(self, since);
		return;
	}
	if (g_strcmp0(value, "today") == 0)
	{
		g_autoptr(GDateTime) local = g_date_time_new_now_local();
		g_autoptr(GDateTime) midnight = g_date_time_new_local(g_date_time_get_year(local),
		                                                      g_date_time_get_month(local),
		                                                      g_date_time_get_day_of_month(local), 0, 0, 0);

		run_range(self, g_date_time_to_unix(midnight) * 1000);
		return;
	}
	if (g_strcmp0(value, "custom") == 0)
	{
		lattice_minibuffer_read(lattice_commands_get_minibuffer(self), "Since (90m, 3h, 2d, 1w, 2026-12-01 09:30):",
		                        NULL, NULL, NULL, NULL, NULL, FALSE, on_since_typed, g_object_ref(self),
		                        g_object_unref);
		return;
	}
	if (lattice_commands_ai_parse_since(value, now, &since))
		run_range(self, since);
}

static void
cmd_summarize_range(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	GPtrArray *choices;
	gint64 since = 0;

	(void)user_data;
	if (lattice_commands_get_room_id(self) == NULL)
	{
		say(self, "Open a room first");
		return;
	}
	if (argument != NULL && *argument != '\0')
	{
		if (lattice_commands_ai_parse_since(argument, g_get_real_time() / 1000, &since))
			run_range(self, since);
		else
			on_range_chosen(argument, NULL, self);
		return;
	}
	choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "The last hour", NULL, "1h"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Since I last read", NULL, "read"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Today", NULL, "today"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "The last 24 hours", NULL, "24h"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "The last 7 days", NULL, "7d"));
	g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "Since\xe2\x80\xa6",
	                                               "a time back or a date", "custom"));
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self), "Summarize:", NULL, choices, NULL, NULL, NULL,
	                        TRUE, on_range_chosen, g_object_ref(self), g_object_unref);
	g_ptr_array_unref(choices);
}

/* ── catch up, ask, rephrase ─────────────────────────────────────────── */

static void
cmd_catch_up(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_CATCH_UP);

	(void)argument;
	(void)user_data;
	run_request(self, request);
}

static void
ask_question(
	LatticeCommands *self,
	const gchar     *question
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_ASK_HISTORY);

	lattice_ai_request_set_text(request, question);
	run_request(self, request);
}

static void
on_question_typed(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	(void)candidate;
	if (value != NULL && *value != '\0')
		ask_question(user_data, value);
}

static void
cmd_ask(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (argument != NULL && *argument != '\0')
	{
		ask_question(self, argument);
		return;
	}
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self), "Ask your history:", NULL, NULL, NULL, NULL,
	                        NULL, FALSE, on_question_typed, g_object_ref(self), g_object_unref);
}

typedef struct
{
	LatticeCommands *self;
	gchar           *draft;
} Draft;

static void
draft_free(
	gpointer data
){
	Draft *d = data;

	g_object_unref(d->self);
	g_free(d->draft);
	g_free(d);
}

static void
on_tone_chosen(
	const gchar            *value,
	const LatticeCandidate *candidate,
	gpointer                user_data
){
	Draft *d = user_data;
	g_autoptr(LatticeAiRequest) request = NULL;
	GEnumClass *tones;
	GEnumValue *tone;

	(void)candidate;
	if (value == NULL || *value == '\0')
		return;
	tones = g_type_class_ref(LATTICE_TYPE_AI_TONE);
	tone = g_enum_get_value_by_nick(tones, value);
	request = lattice_ai_request_new(LATTICE_AI_FEATURE_REPHRASE);
	lattice_ai_request_set_text(request, d->draft);
	lattice_ai_request_set_tone(request, tone != NULL ? (LatticeAiTone)tone->value : LATTICE_AI_TONE_CLEARER);
	g_type_class_unref(tones);
	if (lattice_commands_get_room_id(d->self) != NULL)
		lattice_ai_request_set_room_id(request, lattice_commands_get_room_id(d->self));
	run_request(d->self, request);
}

/**
 * lattice_commands_ai_rephrase:
 * @self: a #LatticeCommands
 * @draft: the composer's text
 *
 * Asks how to rephrase @draft (clearer, shorter, friendlier, more formal,
 * grammar only), then rephrases it under the open room's rules.  The
 * answer comes back through #LatticeCommands::ai-result; the frontend
 * offers to replace the draft with it.  Nothing is ever sent.  Frontends
 * bind their composer's ai-rephrase key to this.
 */
void
lattice_commands_ai_rephrase(
	LatticeCommands *self,
	const gchar     *draft
){
	GPtrArray *choices;
	Draft *d;
	guint i;

	g_return_if_fail(LATTICE_IS_COMMANDS(self));
	if (draft == NULL || strspn(draft, " \t\r\n") == strlen(draft))
	{
		say(self, "Write something in the composer first");
		return;
	}
	choices = g_ptr_array_new_with_free_func((GDestroyNotify)lattice_candidate_free);
	for (i = LATTICE_AI_TONE_CLEARER; i <= LATTICE_AI_TONE_GRAMMAR; i++)
	{
		GEnumClass *tones = g_type_class_ref(LATTICE_TYPE_AI_TONE);
		GEnumValue *value = g_enum_get_value(tones, (gint)i);

		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN,
		                                               lattice_ai_tone_get_label((LatticeAiTone)i), NULL,
		                                               value->value_nick));
		g_type_class_unref(tones);
	}
	d = g_new0(Draft, 1);
	d->self = g_object_ref(self);
	d->draft = g_strdup(draft);
	lattice_minibuffer_read(lattice_commands_get_minibuffer(self), "Rephrase:", NULL, choices, NULL, NULL, NULL,
	                        TRUE, on_tone_chosen, d, draft_free);
	g_ptr_array_unref(choices);
}

static void
cmd_rephrase(
	LatticeCommands *self,
	const gchar     *argument,
	gpointer         user_data
){
	(void)user_data;
	if (argument == NULL || *argument == '\0')
	{
		say(self, "Rephrase works on the composer's text: use its key (C-c a p) or /rephrase TEXT");
		return;
	}
	lattice_commands_ai_rephrase(self, argument);
}

/* ── message actions, slash commands, registration ───────────────────── */

/**
 * lattice_commands_ai_add_actions_internal: (skip)
 *
 * The AI items of a message's actions, by what the message is and what
 * the room allows: Summarize and Action items for any message, Summarize
 * audio/video for audio, video and video links, Describe image for an
 * image.
 */
void
lattice_commands_ai_add_actions_internal(
	LatticeCommands     *self,
	const gchar         *room_id,
	LatticeTimelineItem *item,
	GPtrArray           *choices
){
	LatticeAi *ai = ai_of(self);
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);
	LatticeApp *app = lattice_commands_get_app_internal(self);
	gboolean has_link = FALSE;

	if (ai == NULL || !lattice_ai_get_enabled(ai))
		return;
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_SUMMARIZE, room_id))
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "AI: Summarize",
		                                               lattice_timeline_item_get_thread(item) != NULL ||
		                                               lattice_timeline_item_get_thread_root(item) != NULL ?
		                                               "the whole thread" : "this message", "ai-summarize"));
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_ACTION_ITEMS, room_id))
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "AI: Action items",
		                                               "to-dos and dates, as org", "ai-action-items"));
	if (app != NULL && lattice_timeline_item_get_body(item) != NULL)
	{
		g_auto(GStrv) sites = lattice_config_get_string_list(lattice_app_get_config(app), "media.video.sites");
		g_autofree gchar *link = lattice_video_link_find(lattice_timeline_item_get_body(item),
		                                                 (const gchar * const *)sites);

		has_link = link != NULL;
	}
	if ((kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO || kind == LATTICE_TIMELINE_ITEM_KIND_VIDEO || has_link) &&
	    lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_MEDIA_SUMMARY, room_id))
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN,
		                                               kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO ?
		                                               "AI: Summarize audio" : "AI: Summarize video",
		                                               "transcribed on this computer", "ai-media-summary"));
	if ((kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) &&
	    lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_DESCRIBE_IMAGE, room_id))
		g_ptr_array_add(choices, lattice_candidate_new(LATTICE_CANDIDATE_PLAIN, "AI: Describe image", NULL,
		                                               "ai-describe-image"));
}

/**
 * lattice_commands_ai_run_action_internal: (skip)
 *
 * Runs an AI message action ("ai-summarize", ...).  Returns whether
 * @value was one.
 */
gboolean
lattice_commands_ai_run_action_internal(
	LatticeCommands *self,
	const gchar     *room_id,
	const gchar     *event_id,
	const gchar     *value
){
	static const struct { const gchar *value; LatticeAiFeature feature; } map[] = {
		{ "ai-summarize", LATTICE_AI_FEATURE_SUMMARIZE },
		{ "ai-action-items", LATTICE_AI_FEATURE_ACTION_ITEMS },
		{ "ai-media-summary", LATTICE_AI_FEATURE_MEDIA_SUMMARY },
		{ "ai-describe-image", LATTICE_AI_FEATURE_DESCRIBE_IMAGE },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(map); i++)
	{
		if (g_strcmp0(value, map[i].value) == 0)
		{
			run_for_message(self, map[i].feature, room_id, event_id);
			return TRUE;
		}
	}
	return FALSE;
}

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
 * lattice_commands_ai_run_slash_internal: (skip)
 *
 * The AI slash commands: /summarize (/tldr) [$event], /range [since],
 * /catchup, /rephrase TEXT, /ask QUESTION, /actions [$event],
 * /transcribe [$event | URL | path], /describe [$event].
 */
gboolean
lattice_commands_ai_run_slash_internal(
	LatticeCommands *self,
	const gchar     *command,
	const gchar     *argument
){
	static const struct { const gchar *slash; const gchar *command; } map[] = {
		{ "summarize", "ai-summarize" }, { "tldr", "ai-summarize" }, { "range", "ai-summarize-range" },
		{ "catchup", "ai-catch-up" }, { "rephrase", "ai-rephrase" }, { "ask", "ai-ask" },
		{ "actions", "ai-action-items" }, { "transcribe", "ai-media-summary" },
		{ "describe", "ai-describe-image" }, { "callnotes", "ai-call-notes" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(map); i++)
	{
		SlashLater *later;

		if (g_strcmp0(command, map[i].slash) != 0)
			continue;
		/* after the composer has finished with the line, as the search ones do */
		later = g_new0(SlashLater, 1);
		later->self = g_object_ref(self);
		later->line = argument != NULL && *argument != '\0' ? g_strconcat(map[i].command, " ", argument, NULL)
		                                                    : g_strdup(map[i].command);
		g_idle_add(run_slash_later, later);
		return TRUE;
	}
	return FALSE;
}

/**
 * lattice_commands_register_ai_internal: (skip)
 */
void
lattice_commands_register_ai_internal(
	LatticeCommands *self
){
	lattice_commands_register(self, "ai-summarize", "AI: summarize a message, or its whole thread", cmd_summarize,
	                          NULL, NULL);
	lattice_commands_register(self, "ai-summarize-range", "AI: summarize the room over a time range",
	                          cmd_summarize_range, NULL, NULL);
	lattice_commands_register(self, "ai-catch-up", "AI: what did I miss (every room with unread messages)",
	                          cmd_catch_up, NULL, NULL);
	lattice_commands_register(self, "ai-rephrase", "AI: rephrase the composer's text", cmd_rephrase, NULL, NULL);
	lattice_commands_register(self, "ai-media-summary", "AI: summarize audio, video or a video link (transcribed here)",
	                          cmd_media_summary, NULL, NULL);
	lattice_commands_register(self, "ai-ask", "AI: ask your history a question (writes an LQL query)", cmd_ask,
	                          NULL, NULL);
	lattice_commands_register(self, "ai-action-items", "AI: to-dos and dates in a message or thread, as org",
	                          cmd_action_items, NULL, NULL);
	lattice_commands_register(self, "ai-describe-image", "AI: describe an image", cmd_describe_image, NULL, NULL);
	lattice_commands_register(self, "ai-call-notes", "AI: notes from a recording (transcribed here)",
	                          cmd_call_notes, NULL, NULL);
	lattice_commands_register(self, "ai-record-call", "AI: record this call for notes (asks, and tells the room)",
	                          cmd_record_call, NULL, NULL);
}
