/* lattice-web-ai.c - the AI pane in the browser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * /ai/run builds a LatticeAiRequest for one feature (summarize a message
 * or its thread, summarize a time range, catch up, rephrase the draft,
 * summarize a media message, ask your history, action items) and asks
 * the library first (lattice_ai_check()): the gate, the room kind, the
 * destination are LatticeAi's decisions, never this file's.
 *
 * When the library answers LATTICE_ERROR_NEEDS_CONFIRMATION the page
 * shows the library's confirmation (lattice_ai_get_pending_confirmation())
 * one step at a time, its heading, body and accept label as escaped
 * text: one step for a remote provider, two for an encrypted room (the
 * second headed "ARE YOU REALLY SURE!?").  Each POST /ai/confirm names
 * the step it answers and must be the step the page asked; only after
 * the last one is the agreement recorded
 * (lattice_ai_confirmation_accept(), saved in the background) and the
 * request run.  Cancel sends nothing.
 *
 * The answer streams: LatticeAi::delta pieces of the running request go
 * to every open page as "ai-delta" server-sent events, which the page's
 * script appends as text (never markup).  The finished answer is the
 * library's cleaned text, shown escaped, with Copy, Insert into composer
 * and Stop.  An ask-history answer is a query: shown, and opened in the
 * query pane only on a click, never run for the user.
 *
 * Describing an attached image and call notes stay with the desktop and
 * terminal apps (they need a file chooser or a microphone).
 */

#include "lattice-web-private.h"

#include <string.h>

#define dress lattice_web_dress
#define adopt lattice_web_adopt
#define span lattice_web_span
#define finish lattice_web_finish

/* the features the browser offers (describe-image and call notes: GTK, TUI) */
static const LatticeAiFeature offered[] = {
	LATTICE_AI_FEATURE_SUMMARIZE,
	LATTICE_AI_FEATURE_SUMMARIZE_RANGE,
	LATTICE_AI_FEATURE_CATCH_UP,
	LATTICE_AI_FEATURE_REPHRASE,
	LATTICE_AI_FEATURE_MEDIA_SUMMARY,
	LATTICE_AI_FEATURE_ASK_HISTORY,
	LATTICE_AI_FEATURE_ACTION_ITEMS
};

static gboolean
is_offered(
	LatticeAiFeature feature
){
	guint i;

	for (i = 0; i < G_N_ELEMENTS(offered); i++)
	{
		if (offered[i] == feature)
			return TRUE;
	}
	return FALSE;
}

static void
ai_changed(
	LatticeWebBackend *self
){
	self->ai_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* Forgets the last answer and any agreement still asked. */
static void
ai_reset(
	LatticeWebBackend *self
){
	g_clear_pointer(&self->ai_pending, lattice_ai_request_unref);
	g_clear_pointer(&self->ai_confirm, lattice_ai_confirmation_unref);
	self->ai_step = 0;
	if (self->ai_text != NULL)
		g_string_truncate(self->ai_text, 0);
	g_clear_pointer(&self->ai_notice, g_free);
	g_clear_pointer(&self->ai_source, g_free);
	g_clear_pointer(&self->ai_lql, g_free);
	self->ai_done = FALSE;
}

/*
 * lattice_web_ai_stop:
 *
 * Stops the running request (Stop, and the frontend's end); the answer
 * so far stays.
 */
void
lattice_web_ai_stop(
	LatticeWebBackend *self
){
	if (self->ai_running != NULL)
		g_cancellable_cancel(self->ai_running);
	g_clear_object(&self->ai_running);
	g_clear_pointer(&self->ai_current, lattice_ai_request_unref);
}

/* ── running ─────────────────────────────────────────────────────────── */

/* LatticeAi::delta: a piece of the running request, to the open pages */
static void
on_ai_delta(
	LatticeAi        *ai,
	LatticeAiRequest *request,
	const gchar      *text,
	gpointer          user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autofree gchar *piece = NULL;
	gchar *p;
	guint i;

	(void)ai;
	if (request != self->ai_current || text == NULL || !g_utf8_validate(text, -1, NULL))
		return;
	g_string_append(self->ai_text, text);
	/* behind the gate the answer is kept, not sent: the pane shows all of
	 * it once the lock is open */
	if (lattice_web_needs_gate(self))
		return;
	/* a CR would end an event line early: pieces carry LF only */
	piece = g_strdup(text);
	for (p = piece; *p != '\0'; p++)
	{
		if (*p == '\r')
			*p = '\n';
	}
	for (i = 0; i < self->streams->len; i++)
	{
		HtmxSseConnection *conn = g_ptr_array_index(self->streams, i);

		if (htmx_sse_connection_is_connected(conn))
			htmx_sse_connection_send_event(conn, "ai-delta", piece, NULL);
	}
}

typedef struct
{
	LatticeWebBackend *self;      /* ref */
	LatticeAiRequest  *request;   /* ref */
} Running;

static void ask_confirmation(LatticeWebBackend *self, LatticeAiRequest *request, LatticeAiConfirmation *confirm);

static void
on_ai_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Running *r = user_data;
	LatticeWebBackend *self = r->self;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeAiResult) answer = lattice_ai_run_finish(LATTICE_AI(source), result, &error);

	/* an older request that was replaced: its end is not news */
	if (r->request != self->ai_current)
		goto out;
	g_clear_pointer(&self->ai_current, lattice_ai_request_unref);
	g_clear_object(&self->ai_running);
	self->ai_done = TRUE;
	if (answer == NULL)
	{
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			/* a room kind found while running (catch up): ask, then again */
			LatticeAiConfirmation *confirm = lattice_ai_get_pending_confirmation(LATTICE_AI(source), r->request);

			self->ai_done = FALSE;
			if (confirm != NULL)
				ask_confirmation(self, r->request, confirm);
		}
		else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			self->ai_notice = g_strdup("Stopped.");
		else
			self->ai_notice = g_strdup(error->message);
	}
	else
	{
		/* the library's cleaned answer replaces the streamed pieces */
		g_string_assign(self->ai_text, lattice_ai_result_get_text(answer) != NULL
		                               ? lattice_ai_result_get_text(answer) : "");
		self->ai_source = lattice_ai_result_describe_source(answer);
		if (lattice_ai_result_get_notice(answer) != NULL)
			self->ai_notice = g_strdup(lattice_ai_result_get_notice(answer));
		if (lattice_ai_result_get_feature(answer) == LATTICE_AI_FEATURE_ASK_HISTORY)
			self->ai_lql = g_strdup(lattice_ai_result_get_lql(answer));
		if (lattice_ai_result_get_transcript(answer) != NULL)
			g_string_append_printf(self->ai_text, "\n\nTranscript:\n%s", lattice_ai_result_get_transcript(answer));
	}
	ai_changed(self);
out:
	lattice_ai_request_unref(r->request);
	g_object_unref(r->self);
	g_free(r);
}

/* Runs @request (the gate already said yes), replacing one running. */
static void
start_run(
	LatticeWebBackend *self,
	LatticeAiRequest  *request
){
	LatticeAi *ai = lattice_app_get_ai(self->app);
	Running *r;

	lattice_web_ai_stop(self);
	if (self->ai_delta_id == 0)
		self->ai_delta_id = g_signal_connect(ai, "delta", G_CALLBACK(on_ai_delta), self);
	if (self->ai_text != NULL)
		g_string_truncate(self->ai_text, 0);
	self->ai_done = FALSE;
	self->ai_current = lattice_ai_request_ref(request);
	self->ai_running = g_cancellable_new();
	r = g_new0(Running, 1);
	r->self = g_object_ref(self);
	r->request = lattice_ai_request_ref(request);
	lattice_ai_run_async(ai, request, self->ai_running, on_ai_done, r);
	ai_changed(self);
}

/* The page asks the library's confirmation, from its first step. */
static void
ask_confirmation(
	LatticeWebBackend     *self,
	LatticeAiRequest      *request,
	LatticeAiConfirmation *confirm
){
	g_clear_pointer(&self->ai_pending, lattice_ai_request_unref);
	g_clear_pointer(&self->ai_confirm, lattice_ai_confirmation_unref);
	self->ai_pending = lattice_ai_request_ref(request);
	self->ai_confirm = confirm;
	self->ai_step = 0;
	ai_changed(self);
}

/* ── rendering ───────────────────────────────────────────────────────── */

/* The confirmation's current step: heading, body, accept, cancel. */
static HtmxSection *
confirm_card(
	LatticeWebBackend *self
){
	HtmxSection *card = htmx_section_new();
	HtmxDiv *buttons = htmx_div_new();
	guint n = lattice_ai_confirmation_get_n_steps(self->ai_confirm);
	g_autofree gchar *step = g_strdup_printf("%u", self->ai_step);
	g_autofree gchar *accept_vals = lattice_web_vals("step", step, "answer", "accept", NULL);
	g_autofree gchar *cancel_vals = lattice_web_vals("step", step, "answer", "cancel", NULL);
	g_autofree gchar *counter = NULL;

	dress(card, "card ai-confirm", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(card), "role", "alertdialog");
	adopt(card, dress(htmx_h3_new(), NULL, lattice_ai_confirmation_get_heading(self->ai_confirm, self->ai_step)));
	if (n > 1)
	{
		counter = g_strdup_printf("Step %u of %u", self->ai_step + 1, n);
		adopt(card, dress(htmx_p_new(), "dim", counter));
	}
	adopt(card, dress(htmx_p_new(), "ai-confirm-body", lattice_ai_confirmation_get_body(self->ai_confirm,
	                                                                                    self->ai_step)));
	dress(buttons, "verify-actions", NULL);
	/* Cancel first: it is the safe answer */
	adopt(buttons, lattice_web_action_button("Cancel", NULL, "/ai/confirm", cancel_vals, "#ai", NULL));
	adopt(buttons, lattice_web_action_button(lattice_ai_confirmation_get_accept_label(self->ai_confirm, self->ai_step),
	                                         "destructive", "/ai/confirm", accept_vals, "#ai", NULL));
	adopt(card, buttons);
	return card;
}

/* The feature choice for a room: the ones the library allows there. */
static HtmxSection *
room_features(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	LatticeAi *ai = lattice_app_get_ai(self->app);
	HtmxSection *card = htmx_section_new();
	gboolean any = FALSE;

	dress(card, "card ai-features", NULL);
	adopt(card, dress(htmx_h3_new(), NULL, "Ask about this room"));
	/* summarize a time range */
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_SUMMARIZE_RANGE, room_id))
	{
		HtmxForm *form = htmx_form_new();
		HtmxSelect *since = htmx_select_new_with_name("since");
		static const gchar *const ranges[][2] = { { "1h", "the last hour" }, { "1d", "the last day" },
		                                          { "7d", "the last week" } };
		HtmxButton *go = htmx_button_new_with_label(lattice_ai_feature_get_label(LATTICE_AI_FEATURE_SUMMARIZE_RANGE));
		guint i;

		any = TRUE;
		dress(form, "setting", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/ai/run");
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#chat");
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
		adopt(form, htmx_input_new_hidden("feature", lattice_ai_feature_get_key(LATTICE_AI_FEATURE_SUMMARIZE_RANGE)));
		adopt(form, htmx_input_new_hidden("room", room_id));
		for (i = 0; i < G_N_ELEMENTS(ranges); i++)
			adopt(since, htmx_option_new_with_value(ranges[i][0], ranges[i][1]));
		htmx_element_set_attribute(HTMX_ELEMENT(since), "aria-label", "Since");
		adopt(form, since);
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
	}
	/* ask your history */
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_ASK_HISTORY, room_id))
	{
		HtmxForm *form = htmx_form_new();
		HtmxInput *question = htmx_input_new(HTMX_INPUT_TEXT);
		HtmxButton *go = htmx_button_new_with_label("Ask");

		any = TRUE;
		dress(form, "setting", NULL);
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/ai/run");
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#chat");
		htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
		adopt(form, htmx_input_new_hidden("feature", lattice_ai_feature_get_key(LATTICE_AI_FEATURE_ASK_HISTORY)));
		adopt(form, htmx_input_new_hidden("room", room_id));
		htmx_input_set_name(question, "text");
		htmx_element_set_attribute(HTMX_ELEMENT(question), "maxlength", "2000");
		htmx_element_set_attribute(HTMX_ELEMENT(question), "placeholder", "Ask your history (it writes a query)");
		htmx_element_set_attribute(HTMX_ELEMENT(question), "aria-label", "Question");
		adopt(form, question);
		htmx_button_set_button_type(go, HTMX_BUTTON_SUBMIT);
		adopt(form, go);
		adopt(card, form);
	}
	if (!any)
		adopt(card, dress(htmx_p_new(), "dim",
		                  "No AI feature is allowed in this room (ai.features, per room kind)."));
	return card;
}

/*
 * ai_part:
 *
 * #ai: the confirmation step being asked, or the request and its
 * answer: the text (streamed, then the library's), where it came from,
 * the notice, and the buttons the state allows.
 */
static HtmxDiv *
ai_part(
	LatticeWebBackend *self
){
	HtmxDiv *part = htmx_div_new();
	HtmxDiv *buttons;
	HtmxPre *answer;
	gboolean running = self->ai_current != NULL;

	htmx_element_set_id(HTMX_ELEMENT(part), "ai");
	dress(part, "ai-pane", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", "/ai?part=1");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "data-state", self->ai_confirm != NULL ? "confirm"
	                                                             : running ? "running"
	                                                             : self->ai_done ? "done" : "idle");
	if (self->ai_confirm != NULL)
	{
		adopt(part, confirm_card(self));
		return part;
	}
	if (self->ai_title != NULL)
		adopt(part, dress(htmx_h3_new(), NULL, self->ai_title));
	if (running)
		adopt(part, dress(htmx_p_new(), "dim", "Writing\xe2\x80\xa6"));
	/* the answer: text only; the script appends streamed pieces as text */
	answer = htmx_pre_new();
	htmx_element_set_id(HTMX_ELEMENT(answer), "ai-answer");
	dress(answer, "ai-answer", self->ai_text != NULL ? self->ai_text->str : "");
	htmx_element_set_attribute(HTMX_ELEMENT(answer), "aria-live", "polite");
	adopt(part, answer);
	if (self->ai_source != NULL)
		adopt(part, dress(htmx_p_new(), "dim ai-source", self->ai_source));
	if (self->ai_notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", self->ai_notice));
	if (self->ai_lql != NULL)
	{
		g_autofree gchar *url = lattice_web_url_with("/query", "q", self->ai_lql);

		adopt(part, dress(htmx_p_new(), NULL, "The answer is a query. Check it, then run it yourself:"));
		adopt(part, dress(htmx_pre_new(), "ai-lql", self->ai_lql));
		adopt(part, lattice_web_pane_link("/", url, "button-link", "Open in the query pane"));
	}
	buttons = htmx_div_new();
	dress(buttons, "verify-actions", NULL);
	if (running)
		adopt(buttons, lattice_web_action_button("Stop", "destructive", "/ai/stop", "{}", "#ai", NULL));
	else if (self->ai_done && self->ai_text != NULL && self->ai_text->len > 0)
	{
		HtmxButton *copy = htmx_button_new_with_label("Copy");

		/* the script copies #ai-answer's text to the clipboard */
		htmx_button_set_button_type(copy, HTMX_BUTTON_BUTTON);
		htmx_element_set_attribute(HTMX_ELEMENT(copy), "data-copy", "ai-answer");
		adopt(buttons, copy);
		if (self->ai_room != NULL)
		{
			g_autofree gchar *vals = lattice_web_vals("room", self->ai_room, NULL);

			adopt(buttons, lattice_web_action_button("Insert into composer", "suggested", "/ai/insert", vals, "#chat",
			                                         NULL));
		}
	}
	adopt(part, buttons);
	return part;
}

/**
 * lattice_web_render_ai:
 * @self: the backend
 * @pane: %TRUE for the whole chat pane, %FALSE for #ai only
 *
 * The AI pane: the room's features (when the answer is about a room), a
 * confirmation step being asked, or the answer streaming in.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_ai(
	LatticeWebBackend *self,
	gboolean           pane
){
	LatticeAi *ai = lattice_app_get_ai(self->app);
	HtmxDiv *part;
	HtmxDiv *holder;

	if (!pane)
		return finish(ai_part(self));
	holder = htmx_div_new();
	dress(holder, "ai-page-body", NULL);
	if (!lattice_ai_get_enabled(ai))
		adopt(holder, dress(htmx_p_new(), "placeholder",
		                    lattice_ai_is_supported() ? "AI is off (ai.enabled). Turn it on in the desktop or terminal app."
		                                              : "This lattice was built without AI (make AI=1)."));
	else if (self->ai_room != NULL && self->ai_confirm == NULL)
		adopt(holder, room_features(self, self->ai_room));
	part = ai_part(self);
	adopt(holder, part);
	return lattice_web_render_pane(self, "ai-page", "AI", self->ai_room, finish(holder));
}

/* ── routes ──────────────────────────────────────────────────────────── */

/* GET /ai[?room=ID][&part=1]: the AI pane (for a room), or its part. */
static HtmxResponse *
handle_ai(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *room_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (g_strcmp0(htmx_request_get_query_param(request, "part"), "1") == 0)
		return lattice_web_html(lattice_web_render_ai(self, FALSE));
	lattice_web_widgets_hide(self);
	room_id = lattice_web_request_room(self, request);
	if (room_id != NULL && self->ai_current == NULL && self->ai_confirm == NULL)
	{
		g_free(self->ai_room);
		self->ai_room = g_strdup(room_id);
	}
	return lattice_web_html(lattice_web_render_ai(self, TRUE));
}

/* A bounded UTF-8 text field, or NULL. */
static const gchar *
text_field(
	HtmxRequest *request,
	const gchar *name
){
	const gchar *v = lattice_web_param(request, name);

	if (v == NULL || strlen(v) > LATTICE_WEB_MAX_QUERY || !g_utf8_validate(v, -1, NULL))
		return NULL;
	return v;
}

/*
 * handle_ai_run:
 *
 * POST /ai/run (feature, room, event, text, since, tone): builds the
 * request for the feature, asks the library's gate, and answers with the
 * AI pane: the refusal, the first confirmation step, or the answer
 * streaming in.  Unknown features and the two the browser does not offer
 * are 404.
 */
static HtmxResponse *
handle_ai_run(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeAi *ai = lattice_app_get_ai(self->app);
	HtmxResponse *gate;
	LatticeAiFeature feature;
	g_autoptr(LatticeAiRequest) req = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *room_id;
	const gchar *event_id;
	const gchar *text;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (!lattice_ai_feature_from_key(lattice_web_param(request, "feature"), &feature) || !is_offered(feature))
		return lattice_web_not_found();
	room_id = lattice_web_request_room(self, request);
	event_id = lattice_web_valid_id(lattice_web_param(request, "event"));
	text = text_field(request, "text");
	lattice_web_widgets_hide(self);

	/* the request, as the commands build it */
	req = lattice_ai_request_new(feature);
	switch (feature)
	{
	case LATTICE_AI_FEATURE_SUMMARIZE:
	case LATTICE_AI_FEATURE_ACTION_ITEMS:
	case LATTICE_AI_FEATURE_MEDIA_SUMMARY:
		if (room_id == NULL || event_id == NULL || lattice_web_lookup_item(self, room_id, event_id) == NULL)
			return lattice_web_not_found();
		lattice_ai_request_set_room_id(req, room_id);
		lattice_ai_request_set_event_id(req, event_id);
		break;
	case LATTICE_AI_FEATURE_SUMMARIZE_RANGE:
	{
		gint64 since = 0;

		if (room_id == NULL ||
		    !lattice_commands_ai_parse_since(lattice_web_param(request, "since"), g_get_real_time() / 1000, &since))
			return lattice_web_not_found();
		lattice_ai_request_set_room_id(req, room_id);
		lattice_ai_request_set_range(req, since, 0);
		break;
	}
	case LATTICE_AI_FEATURE_REPHRASE:
	{
		GEnumClass *tones = g_type_class_ref(LATTICE_TYPE_AI_TONE);
		GEnumValue *tone = g_enum_get_value_by_nick(tones, lattice_web_param(request, "tone") != NULL
		                                                   ? lattice_web_param(request, "tone") : "clearer");

		if (text == NULL || *text == '\0' || room_id == NULL)
		{
			g_type_class_unref(tones);
			return lattice_web_not_found();
		}
		lattice_ai_request_set_text(req, text);
		lattice_ai_request_set_tone(req, tone != NULL ? (LatticeAiTone)tone->value : LATTICE_AI_TONE_CLEARER);
		lattice_ai_request_set_room_id(req, room_id);
		g_type_class_unref(tones);
		break;
	}
	case LATTICE_AI_FEATURE_ASK_HISTORY:
		if (text == NULL || *text == '\0')
			return lattice_web_not_found();
		lattice_ai_request_set_text(req, text);
		if (room_id != NULL)
			lattice_ai_request_set_room_id(req, room_id);
		break;
	case LATTICE_AI_FEATURE_CATCH_UP:
	default:
		break;
	}

	ai_reset(self);
	g_free(self->ai_title);
	self->ai_title = g_strdup(lattice_ai_feature_get_label(feature));
	g_free(self->ai_room);
	self->ai_room = g_strdup(room_id);
	if (lattice_ai_check(ai, req, &error))
		start_run(self, req);
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		LatticeAiConfirmation *confirm = lattice_ai_get_pending_confirmation(ai, req);

		if (confirm != NULL)
			ask_confirmation(self, req, confirm);
		else
			self->ai_notice = g_strdup(error->message);
	}
	else
	{
		/* refused by the gate: nothing was sent */
		self->ai_notice = g_strdup(error->message);
		self->ai_done = TRUE;
	}
	return lattice_web_html(lattice_web_render_ai(self, TRUE));
}

/*
 * handle_ai_confirm:
 *
 * POST /ai/confirm (step, answer=accept|cancel): the answer to the step
 * the page shows.  A step that is not the one asked (an accept of step 2
 * before step 1) is refused and changes nothing.  Accepting the last
 * step records the agreement and runs the request; cancelling any step
 * sends nothing.
 */
static HtmxResponse *
handle_ai_confirm(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *answer;
	guint64 step;
	g_autoptr(LatticeAiRequest) req = NULL;
	g_autoptr(LatticeAiConfirmation) confirm = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	answer = lattice_web_param(request, "answer");
	if (self->ai_confirm == NULL || self->ai_pending == NULL ||
	    !g_ascii_string_to_unsigned(lattice_web_param(request, "step"), 10, 0, 16, &step, NULL) ||
	    (guint)step != self->ai_step)
		return lattice_web_not_found();
	if (g_strcmp0(answer, "cancel") == 0)
	{
		ai_reset(self);
		self->ai_notice = g_strdup("Nothing was sent.");
		self->ai_done = TRUE;
		ai_changed(self);
		return lattice_web_html(lattice_web_render_ai(self, FALSE));
	}
	if (g_strcmp0(answer, "accept") != 0)
		return lattice_web_not_found();
	if (self->ai_step + 1 < lattice_ai_confirmation_get_n_steps(self->ai_confirm))
	{
		self->ai_step++;
		ai_changed(self);
		return lattice_web_html(lattice_web_render_ai(self, FALSE));
	}
	/* every step accepted: the agreement is recorded, then the request runs */
	req = g_steal_pointer(&self->ai_pending);
	confirm = g_steal_pointer(&self->ai_confirm);
	self->ai_step = 0;
	lattice_ai_confirmation_accept(confirm, lattice_app_get_config(self->app));
	lattice_config_save_in_background(lattice_app_get_config(self->app));
	start_run(self, req);
	return lattice_web_html(lattice_web_render_ai(self, FALSE));
}

/*
 * POST /ai/stop: stops the running request.  The pane then says
 * "Stopped." under what had come so far.  (lattice_web_ai_stop() forgets
 * the request at once, so the run's own end, a cancellation, found it
 * replaced and said nothing: before 0.46.16 Stop left half an answer
 * with no word of why.)
 */
static HtmxResponse *
handle_ai_stop(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)request;
	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (self->ai_current != NULL)
	{
		lattice_web_ai_stop(self);
		self->ai_done = TRUE;
		g_free(self->ai_notice);
		self->ai_notice = g_strdup("Stopped.");
	}
	return lattice_web_html(lattice_web_render_ai(self, FALSE));
}

/*
 * handle_ai_insert:
 *
 * POST /ai/insert (room): the room again, its composer holding the
 * answer as a draft (nothing is sent until the user sends it).
 */
static HtmxResponse *
handle_ai_insert(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *room_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	if (room_id == NULL || !self->ai_done || self->ai_text == NULL || self->ai_text->len == 0)
		return lattice_web_not_found();
	return lattice_web_html(lattice_web_render_chat(self, room_id, NULL, self->ai_text->str, NULL));
}

/*
 * lattice_web_ai_register:
 *
 * The AI routes.
 */
void
lattice_web_ai_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	if (self->ai_text == NULL)
		self->ai_text = g_string_new(NULL);
	htmx_router_get(router, "/ai", handle_ai, self);
	htmx_router_post(router, "/ai/run", handle_ai_run, self);
	htmx_router_post(router, "/ai/confirm", handle_ai_confirm, self);
	htmx_router_post(router, "/ai/stop", handle_ai_stop, self);
	htmx_router_post(router, "/ai/insert", handle_ai_insert, self);
}
