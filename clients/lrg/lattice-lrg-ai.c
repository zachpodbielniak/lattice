/* lattice-lrg-ai.c - what a model answered, and what is asked before one is asked
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * liblattice decides what may run, gathers what is sent and talks to the
 * model (src/ai/); its commands (M-x ai-...) say when to ask, what comes and
 * when it is done.  Here are the question, in its words and with as many
 * steps as it has, and the page at the right edge with the answer.
 *
 * An answer is text and stays text: it is never markup, and nothing in it is
 * sent, run or opened.  It is put into the composer, copied or captured only
 * by the user's own button.
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* ── the question ─────────────────────────────────────────────────────── */

typedef struct
{
	LatticeLrgBackend     *self;
	LatticeAiConfirmation *confirmation;
	guint                  step;
	void                 (*done)(LatticeLrgBackend *self, LatticeAiConfirmation *agreed, gpointer data);
	gpointer               data;
} Agree;

static void
agree_end(
	Agree    *a,
	gboolean  agreed
){
	/* what the user read, not what would be asked by now */
	a->done(a->self, agreed ? a->confirmation : NULL, a->data);
	lattice_ai_confirmation_unref(a->confirmation);
	g_object_unref(a->self);
	g_free(a);
}

static void
on_refused(
	gpointer data
){
	agree_end(data, FALSE);
}

static void ask_step(Agree *a);

static void
on_agreed(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	Agree *a = user_data;

	(void)self;
	(void)yes;
	if (++a->step < lattice_ai_confirmation_get_n_steps(a->confirmation))
		ask_step(a);
	else
		agree_end(a, TRUE);
}

static void
ask_step(
	Agree *a
){
	lattice_lrg_ask_text(a->self, lattice_ai_confirmation_get_heading(a->confirmation, a->step),
	                     lattice_ai_confirmation_get_body(a->confirmation, a->step),
	                     lattice_ai_confirmation_get_accept_label(a->confirmation, a->step), on_agreed, a, on_refused);
}

static void
ask_agreement(
	LatticeLrgBackend     *self,
	LatticeAiConfirmation *confirmation,
	void                 (*done)(LatticeLrgBackend *self, LatticeAiConfirmation *agreed, gpointer data),
	gpointer               data
){
	Agree *a = g_new0(Agree, 1);

	a->self = g_object_ref(self);
	a->confirmation = lattice_ai_confirmation_ref(confirmation);
	a->done = done;
	a->data = data;
	ask_step(a);
}

static void
on_command_answer(
	LatticeLrgBackend     *self,
	LatticeAiConfirmation *agreed,
	gpointer               data
){
	(void)data;
	if (self->commands != NULL)
		lattice_commands_ai_answer(self->commands, agreed != NULL);
}

static gboolean
on_ai_confirm(
	LatticeCommands       *commands,
	LatticeAiConfirmation *confirmation,
	gpointer               user_data
){
	(void)commands;
	ask_agreement(user_data, confirmation, on_command_answer, NULL);
	return TRUE;
}

/* ── the answer ───────────────────────────────────────────────────────── */

typedef struct
{
	LatticeAiFeature  feature;
	gchar            *room_id;
	LatticeChatController *controller; /* the conversation it was asked in, or NULL */
	gchar            *source;     /* where it goes, then where it came from */
	gboolean          remote;
	gboolean          running;
	GString          *streamed;
	LatticeAiResult  *result;
	gchar            *trouble;
} Answer;

static void
answer_free(
	gpointer data
){
	Answer *a = data;

	g_clear_object(&a->controller);
	g_free(a->room_id);
	g_free(a->source);
	g_free(a->trouble);
	g_string_free(a->streamed, TRUE);
	g_clear_pointer(&a->result, lattice_ai_result_unref);
	g_free(a);
}

static gboolean
can_capture(
	LatticeLrgBackend *self
){
	return lattice_plugin_manager_is_command(lattice_app_get_plugins(self->app), "/capture x");
}

static void
answer_fill(
	LatticeLrgForm *form
){
	Answer *a = form->data;
	const gchar *text = a->result != NULL ? lattice_ai_result_get_text(a->result) : a->streamed->str;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, a->source, NULL);
	if (text != NULL && *text != '\0')
		lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "answer", text, NULL)->strong = TRUE;
	else if (a->running)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "Waiting for it\xe2\x80\xa6", NULL);
	if (a->trouble != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, a->trouble, NULL);
	if (a->result != NULL && lattice_ai_result_get_notice(a->result) != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, lattice_ai_result_get_notice(a->result), NULL);
	/* what was heard in a recording: read here, so that the notes can be checked */
	if (a->result != NULL && lattice_ai_result_get_transcript(a->result) != NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, "Transcript", NULL);
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "transcript", lattice_ai_result_get_transcript(a->result),
		                           NULL);
	}
	if (a->running)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "stop", "It is still writing", NULL, "Stop");
	if (a->result == NULL)
		return;
	if (a->feature == LATTICE_AI_FEATURE_REPHRASE)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "replace", "Put it in place of what you wrote",
		                           "Nothing is sent.", "Replace");
	if (lattice_ai_result_get_lql(a->result) != NULL)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "query", "Look at the query it wrote",
		                           "It is shown, not run.", "Open");
	if ((a->feature == LATTICE_AI_FEATURE_ACTION_ITEMS || a->feature == LATTICE_AI_FEATURE_CALL_NOTES) && can_capture(form->self))
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "capture", "Into your notes", "With the org-capture plugin.",
		                           "Capture");
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "copy", "Copy it", NULL, "Copy");
}

static void
answer_closed(
	LatticeLrgForm *form
){
	/* nobody reads on: nothing more is asked of the model */
	if (((Answer *)form->data)->running && form->self->commands != NULL)
		lattice_commands_ai_stop(form->self->commands);
}

static void
answer_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Answer *a = form->data;
	const gchar *text = a->result != NULL ? lattice_ai_result_get_text(a->result) : NULL;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "stop") == 0)
		lattice_commands_ai_stop(self->commands);
	else if (text == NULL)
		return;
	else if (strcmp(id, "copy") == 0)
	{
		g_signal_emit_by_name(self->commands, "copy-text", text);
		lattice_lrg_form_say(form, "Copied");
	}
	else if (strcmp(id, "query") == 0)
		lattice_lrg_show_query(self, lattice_ai_result_get_lql(a->result));
	else if (strcmp(id, "replace") == 0)
	{
		LatticeLrgPane *pane = lattice_lrg_pane_with(self, a->controller);

		/* into the conversation the draft came from, or nowhere */
		if (pane == NULL)
		{
			lattice_lrg_form_say(form, "The conversation it was written in is not open now");
			return;
		}
		lrg_text_area_set_text(pane->entry, text);
		lrg_text_area_set_cursor(pane->entry, strlen(text));
		lattice_lrg_pane_focus(pane);
		lattice_lrg_close_forms(self);
	}
	else if (strcmp(id, "capture") == 0)
	{
		g_autofree gchar *line = g_strconcat("/capture ", text, NULL);
		g_autofree gchar *output = NULL;

		lattice_lrg_form_say(form, lattice_plugin_manager_run_command(lattice_app_get_plugins(self->app), a->room_id, line, &output,
		                                                              &error)
		                     ? (output != NULL ? output : "Captured") : error->message);
	}
}

static const LatticeLrgFormFuncs answer_funcs = {
	.name = "ai", .fill = answer_fill, .act = answer_act, .closed = answer_closed
};

/* The page with the answer, when it is the one in front. */
static LatticeLrgForm *
answer_form(
	LatticeLrgBackend *self
){
	guint i;

	for (i = 0; self->forms != NULL && i < self->forms->len; i++)
		if (((LatticeLrgForm *)g_ptr_array_index(self->forms, i))->funcs == &answer_funcs)
			return g_ptr_array_index(self->forms, i);
	return NULL;
}

/* The library has something better to show than an answer in words. */
void
lattice_lrg_ai_close(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = answer_form(self);

	if (form == NULL)
		return;
	((Answer *)form->data)->running = FALSE;
	lattice_lrg_close_form(form);
}

static void
on_ai_started(
	LatticeCommands  *commands,
	LatticeAiRequest *request,
	const gchar      *destination,
	gpointer          user_data
){
	LatticeLrgBackend *self = user_data;
	const gchar *room = lattice_ai_request_get_room_id(request);
	LatticeLrgForm *form = answer_form(self);
	Answer *a;

	(void)commands;
	if (form != NULL)
	{
		/* the one before it is over: it is not this one that is stopped */
		((Answer *)form->data)->running = FALSE;
		lattice_lrg_close_form(form);
	}
	a = g_new0(Answer, 1);
	a->feature = lattice_ai_request_get_feature(request);
	a->room_id = g_strdup(room != NULL ? room : self->pane->room_id);
	if (g_strcmp0(a->room_id, self->pane->room_id) == 0)
		g_set_object(&a->controller, self->pane->controller);
	a->source = g_strdup_printf("Asked: %s", destination);
	a->running = TRUE;
	a->streamed = g_string_new(NULL);
	form = lattice_lrg_open_form(self, &answer_funcs, lattice_ai_feature_get_label(a->feature), a, answer_free);
	if (form != NULL)
	{
		form->clear = TRUE;
		form->small = TRUE;
		lattice_lrg_shell_relayout(self);
	}
}

static void
on_ai_delta(
	LatticeCommands *commands,
	const gchar     *text,
	gpointer         user_data
){
	LatticeLrgForm *form = answer_form(user_data);
	Answer *a = form != NULL ? form->data : NULL;

	(void)commands;
	if (a == NULL || !a->running)
		return;
	g_string_append(a->streamed, text);
	lattice_lrg_form_update(form);
}

static void
on_ai_failed(
	LatticeCommands *commands,
	const gchar     *message,
	gpointer         user_data
){
	LatticeLrgForm *form = answer_form(user_data);
	Answer *a = form != NULL ? form->data : NULL;

	(void)commands;
	if (a == NULL || !a->running)
	{
		if (message != NULL && *message != '\0')
			lattice_lrg_set_status(user_data, message);
		return;
	}
	a->running = FALSE;
	a->trouble = g_strdup(message != NULL && *message != '\0' ? message : "Stopped.");
	lattice_lrg_form_update(form);
}

static gboolean
on_ai_result(
	LatticeCommands *commands,
	LatticeAiResult *result,
	gpointer         user_data
){
	LatticeLrgForm *form = answer_form(user_data);
	Answer *a = form != NULL ? form->data : NULL;

	(void)commands;
	/* the page was put away: the library shows it its own way */
	if (a == NULL)
		return FALSE;
	a->running = FALSE;
	a->feature = lattice_ai_result_get_feature(result);
	g_clear_pointer(&a->result, lattice_ai_result_unref);
	a->result = lattice_ai_result_ref(result);
	g_free(a->source);
	a->source = lattice_ai_result_describe_source(result);
	lattice_lrg_form_update(form);
	return TRUE;
}

/* ── a picture that waits to be sent, in words ────────────────────────── */

typedef struct
{
	LatticeLrgBackend *self;
	gchar             *room_id;
	LatticeChatController *controller; /* whose picture it is */
	gchar             *mime;
	GBytes            *bytes;
} Caption;

static void
caption_free(
	Caption *c
){
	g_object_unref(c->controller);
	g_object_unref(c->self);
	g_free(c->room_id);
	g_free(c->mime);
	g_clear_pointer(&c->bytes, g_bytes_unref);
	g_free(c);
}

static void caption_run(Caption *c);

static LatticeAiConfirmation *
caption_confirmation(
	Caption *c
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_DESCRIBE_IMAGE);

	lattice_ai_request_set_room_id(request, c->room_id);
	return lattice_ai_get_pending_confirmation(lattice_app_get_ai(c->self->app), request);
}

static void
on_caption_agreed(
	LatticeLrgBackend     *self,
	LatticeAiConfirmation *agreed,
	gpointer               data
){
	Caption *c = data;

	if (agreed == NULL || self->app == NULL)
	{
		caption_free(c);
		return;
	}
	lattice_ai_confirmation_accept(agreed, self->config);
	lattice_config_save_in_background(self->config);
	caption_run(c);
}

static void
on_caption(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Caption *c = user_data;
	LatticeLrgBackend *self = c->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) answer = lattice_ai_run_finish(LATTICE_AI(source), result, &error);
	LatticeLrgPane *pane = self->app != NULL ? lattice_lrg_pane_with(self, c->controller) : NULL;

	if (answer == NULL && self->app != NULL && g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		g_autoptr(LatticeAiConfirmation) confirmation = caption_confirmation(c);

		if (confirmation != NULL)
		{
			ask_agreement(self, confirmation, on_caption_agreed, c);
			return;
		}
	}
	if (self->app == NULL)
		;
	else if (answer == NULL)
		lattice_lrg_set_status(self, error->message);
	else if (pane != NULL && *lrg_text_area_get_text(pane->entry) == '\0')
		lrg_text_area_set_text(pane->entry, lattice_ai_result_get_text(answer));
	else
		lattice_lrg_show_text(self, "A caption", lattice_ai_result_get_text(answer));
	caption_free(c);
}

static void
caption_run(
	Caption *c
){
	g_autoptr(LatticeAiRequest) request = lattice_ai_request_new(LATTICE_AI_FEATURE_DESCRIBE_IMAGE);

	lattice_ai_request_set_room_id(request, c->room_id);
	lattice_ai_request_set_image(request, c->bytes, c->mime);
	lattice_lrg_set_status(c->self, "Asking for a caption\xe2\x80\xa6");
	lattice_ai_run_async(lattice_app_get_ai(c->self->app), request, NULL, on_caption, c);
}

static void
on_caption_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Caption *c = user_data;
	g_autoptr(GError) error = NULL;

	c->bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, &error);
	if (c->bytes == NULL || c->self->app == NULL)
	{
		if (c->self->app != NULL)
			lattice_lrg_set_status(c->self, error->message);
		caption_free(c);
		return;
	}
	caption_run(c);
}

/* A caption for the first picture that waits, into an empty composer. */
void
lattice_lrg_ai_caption(
	LatticeLrgBackend *self
){
	g_autofree gchar *mime = NULL;
	g_autofree gchar *path = lattice_lrg_attach_first_picture(self->pane, &mime);
	g_autoptr(GFile) file = NULL;
	Caption *c;

	if (path == NULL)
	{
		lattice_lrg_set_status(self, "Attach a picture first");
		return;
	}
	c = g_new0(Caption, 1);
	c->self = g_object_ref(self);
	c->room_id = g_strdup(self->pane->room_id);
	c->controller = g_object_ref(self->pane->controller);
	c->mime = g_steal_pointer(&mime);
	file = g_file_new_for_path(path);
	g_file_load_bytes_async(file, NULL, on_caption_read, c);
}

static void
cmd_rephrase(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	LatticeLrgBackend *self = user_data;

	if (argument != NULL && *argument != '\0')
		lattice_commands_ai_rephrase(commands, argument);
	else if (self->pane->room_id == NULL)
		lattice_lrg_set_status(self, "Open a room first");
	else
		lattice_commands_ai_rephrase(commands, lrg_text_area_get_text(self->pane->entry));
}

static void
cmd_caption(
	LatticeCommands *commands,
	const gchar     *argument,
	gpointer         user_data
){
	(void)commands;
	(void)argument;
	lattice_lrg_ai_caption(user_data);
}

void
lattice_lrg_ai_connect(
	LatticeLrgBackend *self
){
	g_signal_connect(self->commands, "ai-confirm", G_CALLBACK(on_ai_confirm), self);
	g_signal_connect(self->commands, "ai-started", G_CALLBACK(on_ai_started), self);
	g_signal_connect(self->commands, "ai-delta", G_CALLBACK(on_ai_delta), self);
	g_signal_connect(self->commands, "ai-failed", G_CALLBACK(on_ai_failed), self);
	g_signal_connect(self->commands, "ai-result", G_CALLBACK(on_ai_result), self);
	lattice_commands_register(self->commands, "ai-rephrase", "AI: rephrase the composer's text", cmd_rephrase, self, NULL);
	lattice_commands_register(self->commands, "ai-caption", "AI: a caption for the picture that waits to be sent", cmd_caption, self,
	                          NULL);
}
