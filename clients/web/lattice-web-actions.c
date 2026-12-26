/* lattice-web-actions.c - what a message, an attachment, a poll and an export do
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The message actions GTK keeps in its message menu, as pages in the
 * chat pane's place: Reply in thread, Pin and Unpin (with the room's
 * pinned messages), Forward (a room picker; an encrypted message into an
 * unencrypted room asks first, as the library requires), Copy text as
 * (plain, Markdown, org: a text box to copy from), View source, Report
 * and Remove with a reason.  Every decision is the library's
 * (LatticeChatController, LatticeRoom, lattice_message_copy_text()); the
 * event always comes from the room's own timeline, never from the page.
 *
 * Attachments (POST /upload): a multipart body, the one route allowed a
 * body larger than web.max_request_kb (lattice-web-backend.c bounds it
 * by web.max_upload_mb and the server's m.upload.size before reading
 * it).  The server's limit is checked again first, then the file is
 * written 0600 into a private 0700 directory on a worker thread and
 * handed to lattice_chat_controller_send_attachment_async(), which
 * strips metadata (media.strip_metadata) and refuses an image it cannot
 * parse.  The directories live as long as the frontend (a retry may read
 * the file again) and are wiped at its end.
 *
 * Polls are created through lattice_chat_controller_send_poll().  An
 * export (lattice_room_export_async()) of an end-to-end encrypted room
 * needs the agreement the library asks for (the plaintext warning); the
 * file is written into a private directory, offered once under a random
 * id as an attachment download, then wiped.
 */

#include "lattice-web-private.h"

#include <string.h>

#define dress lattice_web_dress
#define adopt lattice_web_adopt
#define span lattice_web_span
#define finish lattice_web_finish

/* the longest report or removal reason, and a poll question */
#define MAX_REASON (1000)

/* the most answers a poll may have (the composer's /poll takes as many) */
#define MAX_POLL_ANSWERS (20)

/* One export waiting to be downloaded, under its one-time id. */
typedef struct
{
	gchar *dir;        /* the private directory (wiped after) */
	gchar *path;       /* the file in it */
	gchar *filename;   /* the name the browser saves */
} ExportReady;

static void
export_ready_free(
	gpointer data
){
	ExportReady *e = data;

	if (e->dir != NULL)
		lattice_file_wipe_dir_async(e->dir, NULL, NULL, NULL);
	g_free(e->dir);
	g_free(e->path);
	g_free(e->filename);
	g_free(e);
}

/* downloads waiting, id -> ExportReady (on the backend's object data) */
static GHashTable *
exports(
	LatticeWebBackend *self
){
	GHashTable *table = g_object_get_data(G_OBJECT(self), "lattice-web-exports");

	if (table == NULL)
	{
		table = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, export_ready_free);
		g_object_set_data_full(G_OBJECT(self), "lattice-web-exports", table, (GDestroyNotify)g_hash_table_unref);
	}
	return table;
}

/*
 * request_item:
 *
 * The room and message a request names ("room", "event"), the message
 * from the room's timeline (or one of its threads'); %NULL if either is
 * unknown.
 */
static LatticeTimelineItem *
request_item(
	LatticeWebBackend  *self,
	HtmxRequest        *request,
	const gchar       **room_id
){
	const gchar *event_id;

	*room_id = lattice_web_request_room(self, request);
	event_id = lattice_web_valid_id(lattice_web_param(request, "event"));
	if (*room_id == NULL || event_id == NULL)
		return NULL;
	return lattice_web_lookup_item(self, *room_id, event_id);
}

/* A reason field: bounded UTF-8, blank as NULL; @ok FALSE when malformed. */
static gchar *
request_reason(
	HtmxRequest *request,
	gboolean    *ok
){
	const gchar *reason = lattice_web_param(request, "reason");
	gchar *trimmed;

	*ok = TRUE;
	if (reason == NULL)
		return NULL;
	if (strlen(reason) > MAX_REASON || !g_utf8_validate(reason, -1, NULL))
	{
		*ok = FALSE;
		return NULL;
	}
	trimmed = g_strstrip(g_strdup(reason));
	if (*trimmed == '\0')
		g_clear_pointer(&trimmed, g_free);
	return trimmed;
}

/* A form posting to @action (htmx), the room and event hidden in it. */
static HtmxForm *
hx_form(
	const gchar *action,
	const gchar *target,
	const gchar *room_id,
	const gchar *event_id
){
	HtmxForm *form = htmx_form_new();

	dress(form, "setting", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", target);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	if (room_id != NULL)
		adopt(form, htmx_input_new_hidden("room", room_id));
	if (event_id != NULL)
		adopt(form, htmx_input_new_hidden("event", event_id));
	return form;
}

/* A submit button labelled @label (class @cls). */
static HtmxButton *
submit(
	const gchar *label,
	const gchar *cls
){
	HtmxButton *b = htmx_button_new_with_label(label);

	htmx_button_set_button_type(b, HTMX_BUTTON_SUBMIT);
	if (cls != NULL)
		htmx_element_add_class(HTMX_ELEMENT(b), cls);
	return b;
}

/* The room's name for a title. */
static const gchar *
room_name(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	LatticeRoomListItem *item = self->rooms != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;

	return item != NULL ? lattice_room_list_item_get_name(item) : room_id;
}

/* ── the message's page ──────────────────────────────────────────────── */

/* The message as the page quotes it: sender and body, escaped. */
static HtmxBlockquote *
quote(
	LatticeTimelineItem *item
){
	HtmxBlockquote *q = htmx_blockquote_new();
	const gchar *body = lattice_timeline_item_get_body(item);

	dress(q, "reply-quote", NULL);
	adopt(q, span("sender", lattice_timeline_item_get_sender_name(item)));
	adopt(q, span(NULL, " "));
	adopt(q, span(NULL, body != NULL ? body : ""));
	return q;
}

/* "/@path?room=…&event=…" */
static gchar *
event_url(
	const gchar *path,
	const gchar *room_id,
	const gchar *event_id,
	const gchar *extra
){
	g_autofree gchar *room = g_uri_escape_string(room_id, NULL, FALSE);
	g_autofree gchar *event = g_uri_escape_string(event_id, NULL, FALSE);

	return g_strdup_printf("%s?room=%s&event=%s%s", path, room, event, extra != NULL ? extra : "");
}

/*
 * render_message:
 *
 * The page of one message: the quote, then every action the library
 * allows on it (the same list as GTK's message menu), and the AI ones
 * the library allows in the room.
 */
static gchar *
render_message(
	LatticeWebBackend   *self,
	const gchar         *room_id,
	LatticeTimelineItem *item,
	const gchar         *notice
){
	LatticeChatController *controller = lattice_app_get_chat_controller(self->app, room_id);
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);
	const gchar *event_id = lattice_timeline_item_get_event_id(item);
	g_autofree gchar *href = lattice_web_url_with("/", "room", room_id);
	HtmxDiv *part = htmx_div_new();
	HtmxUl *list = htmx_ul_new();
	gboolean real = event_id != NULL && event_id[0] == '$';

	htmx_element_set_id(HTMX_ELEMENT(part), "message");
	dress(part, "message-page", NULL);
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));
	adopt(part, quote(item));
	dress(list, "info-entries message-actions", NULL);
	/* an undecryptable message: try again, and ask the key backup again */
	if (real && lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
	{
		g_autofree gchar *vals = lattice_web_vals("room", room_id, "event", event_id, NULL);
		HtmxLi *li = htmx_li_new();

		adopt(li, lattice_web_action_button("Retry decryption", "info-entry", "/retry-decrypt", vals, "#message",
		                                    NULL));
		adopt(list, li);
	}
	if (real)
	{
		/* in a thread: it opens (any message can start one) */
		{
			g_autofree gchar *escaped = g_uri_escape_string(room_id, NULL, FALSE);
			g_autofree gchar *root = g_uri_escape_string(lattice_timeline_item_get_thread_root(item) != NULL
			                                             ? lattice_timeline_item_get_thread_root(item) : event_id,
			                                             NULL, FALSE);
			g_autofree gchar *url = g_strdup_printf("/thread?room=%s&root=%s", escaped, root);
			HtmxLi *li = htmx_li_new();

			adopt(li, lattice_web_pane_link(href, url, "info-entry", "Reply in thread"));
			adopt(list, li);
		}
		/* pin or unpin, where the account may */
		if (room != NULL && lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN))
		{
			gboolean pinned = lattice_room_is_pinned(room, event_id);
			g_autofree gchar *vals = lattice_web_vals("room", room_id, "event", event_id, "key", pinned ? "0" : "1",
			                                          NULL);
			HtmxLi *li = htmx_li_new();

			adopt(li, lattice_web_action_button(pinned ? "Unpin" : "Pin", "info-entry", "/pin", vals, "#chat", NULL));
			adopt(list, li);
		}
		if (controller != NULL && lattice_chat_controller_can_forward(controller, item))
		{
			g_autofree gchar *url = event_url("/forward", room_id, event_id, NULL);
			HtmxLi *li = htmx_li_new();

			adopt(li, lattice_web_pane_link(href, url, "info-entry", "Forward\xe2\x80\xa6"));
			adopt(list, li);
		}
	}
	{
		static const gchar *const formats[][2] = { { "plain", "Copy as plain text" }, { "markdown", "Copy as Markdown" },
		                                           { "org", "Copy as org" } };
		guint i;

		for (i = 0; i < G_N_ELEMENTS(formats); i++)
		{
			g_autofree gchar *extra = g_strdup_printf("&format=%s", formats[i][0]);
			g_autofree gchar *url = event_url("/copy", room_id, event_id != NULL ? event_id : "", extra);
			HtmxLi *li = htmx_li_new();

			adopt(li, lattice_web_pane_link(href, url, "info-entry", formats[i][1]));
			adopt(list, li);
		}
	}
	{
		g_autofree gchar *url = event_url("/source", room_id, event_id != NULL ? event_id : "", NULL);
		HtmxLi *li = htmx_li_new();

		adopt(li, lattice_web_pane_link(href, url, "info-entry", "View source"));
		adopt(list, li);
	}
	adopt(part, list);

	/* the AI's message actions, where the library allows them */
	if (real && lattice_ai_get_enabled(lattice_app_get_ai(self->app)))
	{
		static const LatticeAiFeature features[] = { LATTICE_AI_FEATURE_SUMMARIZE, LATTICE_AI_FEATURE_ACTION_ITEMS,
		                                             LATTICE_AI_FEATURE_MEDIA_SUMMARY };
		HtmxDiv *ai = htmx_div_new();
		guint i;

		dress(ai, "verify-actions", NULL);
		for (i = 0; i < G_N_ELEMENTS(features); i++)
		{
			LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);
			gboolean media = kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO || kind == LATTICE_TIMELINE_ITEM_KIND_VIDEO;
			g_autofree gchar *vals = NULL;

			if ((features[i] == LATTICE_AI_FEATURE_MEDIA_SUMMARY) != media ||
			    !lattice_ai_feature_allowed_in_room(lattice_app_get_ai(self->app), features[i], room_id))
				continue;
			vals = lattice_web_vals("feature", lattice_ai_feature_get_key(features[i]), "room", room_id, "event",
			                        event_id, NULL);
			adopt(ai, lattice_web_action_button(lattice_ai_feature_get_label(features[i]), NULL, "/ai/run", vals,
			                                    "#chat", NULL));
		}
		adopt(part, ai);
	}

	/* report and remove: with a reason */
	if (real)
	{
		HtmxForm *report = hx_form("/report", "#chat", room_id, event_id);
		HtmxInput *reason = htmx_input_new(HTMX_INPUT_TEXT);

		htmx_input_set_name(reason, "reason");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "maxlength", "1000");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "placeholder", "Why (sent to your server's admins)");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "aria-label", "Reason for the report");
		adopt(report, reason);
		adopt(report, submit("Report", NULL));
		htmx_element_set_attribute(HTMX_ELEMENT(report), "hx-confirm",
		                           "Report this message to your homeserver's administrators?");
		adopt(part, report);
	}
	if (real && controller != NULL && lattice_chat_controller_can_redact(controller, item))
	{
		HtmxForm *remove = hx_form("/remove", "#chat", room_id, event_id);
		HtmxInput *reason = htmx_input_new(HTMX_INPUT_TEXT);

		htmx_input_set_name(reason, "reason");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "maxlength", "1000");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "placeholder", "Reason (optional)");
		htmx_element_set_attribute(HTMX_ELEMENT(reason), "aria-label", "Reason for removing");
		adopt(remove, reason);
		adopt(remove, submit("Remove", "destructive"));
		htmx_element_set_attribute(HTMX_ELEMENT(remove), "hx-confirm",
		                           "Remove this message for everyone? This cannot be undone.");
		adopt(part, remove);
	}
	{
		g_autofree gchar *title = g_strdup_printf("Message in %s", room_name(self, room_id));

		return lattice_web_render_pane(self, "message-page", title, room_id, finish(part));
	}
}

/* GET /message?room=ID&event=ID: the message's actions. */
static HtmxResponse *
handle_message(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	const gchar *room_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	if (item == NULL)
		return lattice_web_not_found();
	lattice_web_widgets_hide(self);
	return lattice_web_html(render_message(self, room_id, item, NULL));
}

/*
 * POST /retry-decrypt (room, event): decrypts the message again with the
 * keys held now and asks the key backup for its key again
 * (lattice_app_retry_decryption()); the message page answers with what
 * happens.  Behind the guard like every POST.
 */
static HtmxResponse *
handle_retry_decrypt(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	const gchar *room_id;
	gboolean asked;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	if (item == NULL || lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
		return lattice_web_not_found();
	asked = lattice_app_retry_decryption(self->app, room_id, lattice_timeline_item_get_event_id(item));
	return lattice_web_html(render_message(self, room_id, item,
	                                       asked ? "Asking your key backup for the key\xe2\x80\xa6"
	                                             : "Nothing to retry: verify this session or restore your key "
	                                               "backup (Security & Privacy)"));
}

/* ── pins ────────────────────────────────────────────────────────────── */

typedef struct
{
	HtmxResponse      *deferred;   /* owned */
	LatticeWebBackend *self;       /* ref */
	gchar             *room_id;
	gchar             *event_id;
	const gchar       *done;       /* static */
} ActionJob;

static ActionJob *
action_job_new(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id,
	const gchar       *done
){
	ActionJob *job = g_new0(ActionJob, 1);

	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->event_id = g_strdup(event_id);
	job->done = done;
	return job;
}

static void
action_job_free(
	ActionJob *job
){
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->room_id);
	g_free(job->event_id);
	g_free(job);
}

/* The library finished (pin, report): the message's page with what happened. */
static void
on_room_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ActionJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	LatticeTimelineItem *item;

	(void)lattice_room_action_finish(LATTICE_ROOM(source), result, &error);
	item = lattice_web_lookup_item(job->self, job->room_id, job->event_id);
	if (item != NULL)
		response = lattice_web_html(render_message(job->self, job->room_id, item,
		                                           error != NULL ? error->message : job->done));
	else
		response = lattice_web_html(lattice_web_render_chat(job->self, job->room_id, NULL, NULL,
		                                                    error != NULL ? error->message : job->done));
	lattice_web_complete(job->self, job->deferred, response);
	action_job_free(job);
}

/* POST /pin (room, event, key=1 pins, 0 unpins): through LatticeRoom. */
static HtmxResponse *
handle_pin(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	LatticeRoom *room;
	const gchar *room_id;
	const gchar *key;
	gboolean pin;
	ActionJob *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	key = lattice_web_param(request, "key");
	room = room_id != NULL ? lattice_app_get_room(self->app, room_id) : NULL;
	if (item == NULL || room == NULL || (g_strcmp0(key, "1") != 0 && g_strcmp0(key, "0") != 0))
		return lattice_web_not_found();
	pin = g_strcmp0(key, "1") == 0;
	job = action_job_new(self, room_id, lattice_timeline_item_get_event_id(item), pin ? "Pinned." : "Unpinned.");
	lattice_room_set_pinned_async(room, job->event_id, pin, NULL, on_room_action_done, job);
	return g_object_ref(job->deferred);
}

/* A pinned list changed: the pages of its room refresh. */
static void
on_pins_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	(void)position;
	(void)removed;
	(void)added;
	g_hash_table_iter_init(&iter, self->pins);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		if (lattice_pinned_messages_get_items(LATTICE_PINNED_MESSAGES(value)) == model)
			lattice_web_queue_push(self, key);
	}
}

/* The room's pinned messages, followed while the frontend runs. */
static LatticePinnedMessages *
pins_for(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	LatticePinnedMessages *pins = g_hash_table_lookup(self->pins, room_id);

	if (pins == NULL)
	{
		pins = lattice_pinned_messages_new(self->app, room_id);
		g_signal_connect(lattice_pinned_messages_get_items(pins), "items-changed", G_CALLBACK(on_pins_changed), self);
		g_hash_table_insert(self->pins, g_strdup(room_id), pins);
	}
	return pins;
}

/*
 * render_pins:
 *
 * #pins: the room's pinned messages (the library's one-line
 * descriptions), each opening the room at it, and Unpin where the
 * account may.  Refreshes with the room's timeline.
 */
static gchar *
render_pins(
	LatticeWebBackend *self,
	const gchar       *room_id,
	gboolean           pane
){
	LatticePinnedMessages *pins = pins_for(self, room_id);
	GListModel *items = lattice_pinned_messages_get_items(pins);
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);
	g_autofree gchar *base = lattice_web_url_with("/pins", "room", room_id);
	g_autofree gchar *refresh = g_strdup_printf("%s&part=1", base);
	HtmxDiv *part = htmx_div_new();
	HtmxUl *list = htmx_ul_new();
	guint n = g_list_model_get_n_items(items);
	guint i;

	htmx_element_set_id(HTMX_ELEMENT(part), "pins");
	dress(part, "pins", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", refresh);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	dress(list, "thread-list", NULL);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i);
		g_autofree gchar *line = lattice_pinned_messages_describe(item);
		const gchar *event_id = lattice_timeline_item_get_event_id(item);
		g_autofree gchar *open = lattice_web_vals("room", room_id, "event", event_id, NULL);
		HtmxLi *li = htmx_li_new();

		dress(li, "thread", NULL);
		adopt(li, span("thread-preview", line));
		if (event_id != NULL)
			adopt(li, lattice_web_action_button("Open", "act", "/query/open", open, "#chat", NULL));
		if (event_id != NULL && room != NULL && lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN))
		{
			g_autofree gchar *vals = lattice_web_vals("room", room_id, "event", event_id, "key", "0", NULL);

			adopt(li, lattice_web_action_button("Unpin", "act", "/pin", vals, "#chat", NULL));
		}
		adopt(list, li);
	}
	if (n == 0)
		adopt(list, dress(htmx_li_new(), "empty", lattice_pinned_messages_get_loading(pins)
		                                          ? "Loading the pinned messages\xe2\x80\xa6"
		                                          : "Nothing is pinned in this room."));
	adopt(part, list);
	if (!pane)
		return finish(part);
	{
		g_autofree gchar *title = g_strdup_printf("Pinned in %s", room_name(self, room_id));

		return lattice_web_render_pane(self, "pins-page", title, room_id, finish(part));
	}
}

/* GET /pins?room=ID[&part=1] */
static HtmxResponse *
handle_pins(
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
	if (room_id == NULL)
		return lattice_web_not_found();
	return lattice_web_html(render_pins(self, room_id, g_strcmp0(htmx_request_get_query_param(request, "part"),
	                                                             "1") != 0));
}

/* ── forward ─────────────────────────────────────────────────────────── */

/*
 * render_forward:
 *
 * The rooms to forward the message into (every room of the account but
 * this one), one button each; @notice and, when the library asked for
 * it, the agreement button for @asked_to.  @asks: the question about
 * unverified sessions (lattice_web_confirm_ask()).
 */
static gchar *
render_forward(
	LatticeWebBackend   *self,
	const gchar         *room_id,
	LatticeTimelineItem *item,
	const gchar         *notice,
	const gchar         *asked_to,
	const gchar         *asks
){
	const gchar *event_id = lattice_timeline_item_get_event_id(item);
	HtmxDiv *part = htmx_div_new();
	HtmxUl *list = htmx_ul_new();
	guint n = self->rooms != NULL ? g_list_model_get_n_items(G_LIST_MODEL(self->rooms)) : 0;
	guint i;

	dress(part, "forward-page", NULL);
	adopt(part, quote(item));
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), asked_to != NULL ? "warning" : "composer-notice", notice));
	if (asks != NULL)
	{
		HtmxDiv *holder = htmx_div_new();

		htmx_node_set_html_content(HTMX_NODE(holder), asks);
		adopt(part, holder);
	}
	if (asked_to != NULL)
	{
		g_autofree gchar *vals = lattice_web_vals("room", room_id, "event", event_id, "key", asked_to, "confirmed",
		                                          "1", NULL);

		adopt(part, lattice_web_action_button("Forward anyway", "destructive", "/forward", vals, "#chat", NULL));
	}
	dress(list, "info-entries", NULL);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) r = g_list_model_get_item(G_LIST_MODEL(self->rooms), i);
		const gchar *to = lattice_room_list_item_get_room_id(r);
		g_autofree gchar *vals = NULL;
		HtmxLi *li;

		/* not the room itself, an invitation, or a smart folder (no room) */
		if (g_strcmp0(to, room_id) == 0 || (lattice_room_list_item_get_flags(r) & LATTICE_ROOM_FLAGS_INVITE) != 0 ||
		    lattice_room_list_item_get_smart_folder_id(r) != NULL)
			continue;
		vals = lattice_web_vals("room", room_id, "event", event_id, "key", to, NULL);
		li = htmx_li_new();
		adopt(li, lattice_web_action_button(lattice_room_list_item_get_name(r), "info-entry", "/forward", vals,
		                                    "#chat", NULL));
		adopt(list, li);
	}
	adopt(part, list);
	return lattice_web_render_pane(self, "forward-page", "Forward to\xe2\x80\xa6", room_id, finish(part));
}

/* GET /forward?room=ID&event=ID: the room picker. */
static HtmxResponse *
handle_forward_page(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	const gchar *room_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	if (item == NULL)
		return lattice_web_not_found();
	return lattice_web_html(render_forward(self, room_id, item, NULL, NULL, NULL));
}

/* The message "Send anyway" would forward. */
typedef struct
{
	gchar   *room_id;
	gchar   *event_id;
	gboolean confirmed;
} ForwardDraft;

static void
forward_draft_free(
	gpointer data
){
	ForwardDraft *draft = data;

	g_free(draft->room_id);
	g_free(draft->event_id);
	g_free(draft);
}

/*
 * forward_into:
 *
 * Forwards the message @data (a ForwardDraft) into @to, for POST /forward
 * and for its "Send anyway" (LatticeWebSendAgain).  Two questions share the
 * library's error: an encrypted room asks about its unverified sessions,
 * one that is not about being readable by its server.
 */
static HtmxResponse *
forward_into(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *to,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	const ForwardDraft *draft = data;
	LatticeChatController *target = lattice_app_get_chat_controller(self->app, to);
	LatticeTimelineItem *item = lattice_web_lookup_item(self, draft->room_id, draft->event_id);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *asks = NULL;
	g_autofree gchar *done = NULL;
	ForwardDraft *kept;

	(void)request;
	(void)thread;
	if (item == NULL || target == NULL)
		return lattice_web_not_found();
	if (agreed)
		lattice_web_confirm_agree(self, to, NULL);
	if (lattice_chat_controller_forward(target, item, draft->room_id, draft->confirmed, &error))
	{
		done = g_strdup_printf("Forwarded to %s.", room_name(self, to));
		return lattice_web_html(lattice_web_render_chat(self, draft->room_id, NULL, NULL, done));
	}
	if (lattice_chat_controller_get_encrypted(target))
	{
		kept = g_new0(ForwardDraft, 1);
		kept->room_id = g_strdup(draft->room_id);
		kept->event_id = g_strdup(draft->event_id);
		kept->confirmed = draft->confirmed;
		asks = lattice_web_confirm_ask(self, sid, to, NULL, "page", error, forward_into, kept, forward_draft_free);
		return lattice_web_html(render_forward(self, draft->room_id, item, asks == NULL ? error->message : NULL, NULL,
		                                       asks));
	}
	return lattice_web_html(render_forward(self, draft->room_id, item, error->message,
	                                       g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION)
	                                       ? to : NULL, NULL));
}

/*
 * handle_forward:
 *
 * POST /forward (room, event, key = the room to forward into,
 * confirmed=1 after the warning): lattice_chat_controller_forward() in
 * the target room.  An encrypted message into an unencrypted room is
 * refused with LATTICE_ERROR_NEEDS_CONFIRMATION until confirmed: the
 * page then says why and offers "Forward anyway".
 */
static HtmxResponse *
handle_forward(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	ForwardDraft draft;
	const gchar *room_id;
	const gchar *to;
	g_autofree gchar *sid = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	to = lattice_web_valid_id(lattice_web_param(request, "key"));
	if (item == NULL || to == NULL || self->rooms == NULL || lattice_room_list_model_lookup(self->rooms, to) == NULL ||
	    g_strcmp0(to, room_id) == 0)
		return lattice_web_not_found();
	draft.room_id = (gchar *)room_id;
	draft.event_id = (gchar *)lattice_timeline_item_get_event_id(item);
	draft.confirmed = g_strcmp0(lattice_web_param(request, "confirmed"), "1") == 0;
	sid = lattice_web_request_sid(self, request);
	return forward_into(self, request, to, NULL, sid, FALSE, &draft);
}

/* ── copy as, source ─────────────────────────────────────────────────── */

/* GET /copy?room=ID&event=ID&format=plain|markdown|org */
static HtmxResponse *
handle_copy(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	const gchar *room_id;
	const gchar *format;
	LatticeCopyFormat f;
	g_autofree gchar *text = NULL;
	HtmxDiv *part;
	HtmxTextarea *box;
	HtmxButton *copy;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	format = htmx_request_get_query_param(request, "format");
	if (item == NULL)
		return lattice_web_not_found();
	if (g_strcmp0(format, "plain") == 0)
		f = LATTICE_COPY_FORMAT_PLAIN;
	else if (g_strcmp0(format, "markdown") == 0)
		f = LATTICE_COPY_FORMAT_MARKDOWN;
	else if (g_strcmp0(format, "org") == 0)
		f = LATTICE_COPY_FORMAT_ORG;
	else
		return lattice_web_not_found();
	text = lattice_message_copy_text(lattice_timeline_item_get_body(item),
	                                 lattice_timeline_item_get_formatted_body(item), f);
	part = htmx_div_new();
	dress(part, "copy-page", NULL);
	box = htmx_textarea_new_with_name("text");
	htmx_element_set_id(HTMX_ELEMENT(box), "copy-text");
	htmx_textarea_set_rows(box, 10);
	htmx_element_set_attribute(HTMX_ELEMENT(box), "readonly", "readonly");
	htmx_element_set_attribute(HTMX_ELEMENT(box), "aria-label", "The text to copy");
	htmx_node_set_text_content(HTMX_NODE(box), text != NULL ? text : "");
	adopt(part, box);
	copy = htmx_button_new_with_label("Copy");
	htmx_button_set_button_type(copy, HTMX_BUTTON_BUTTON);
	htmx_element_set_attribute(HTMX_ELEMENT(copy), "data-copy", "copy-text");
	adopt(part, copy);
	return lattice_web_html(lattice_web_render_pane(self, "copy-page",
	                                                f == LATTICE_COPY_FORMAT_MARKDOWN ? "Copy as Markdown"
	                                                : f == LATTICE_COPY_FORMAT_ORG ? "Copy as org"
	                                                : "Copy as plain text", room_id, finish(part)));
}

/* GET /source?room=ID&event=ID: what lattice holds for the message, as text. */
static HtmxResponse *
handle_source(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	const gchar *room_id;
	g_autofree gchar *text = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	if (item == NULL)
		return lattice_web_not_found();
	text = lattice_timeline_item_describe_source(item);
	return lattice_web_html(lattice_web_render_pane(self, "source-page", "Message source", room_id,
	                                                finish(dress(htmx_pre_new(), "source", text))));
}

/* ── report, remove ──────────────────────────────────────────────────── */

/* POST /report (room, event, reason): to the homeserver's admins; the reason is never logged. */
static HtmxResponse *
handle_report(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	LatticeRoom *room;
	const gchar *room_id;
	g_autofree gchar *reason = NULL;
	gboolean ok;
	ActionJob *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	reason = request_reason(request, &ok);
	room = room_id != NULL ? lattice_app_get_room(self->app, room_id) : NULL;
	if (item == NULL || room == NULL || !ok)
		return lattice_web_not_found();
	job = action_job_new(self, room_id, lattice_timeline_item_get_event_id(item), "Reported.");
	lattice_room_report_event_async(room, job->event_id, reason, NULL, on_room_action_done, job);
	return g_object_ref(job->deferred);
}

/* POST /remove (room, event, reason): redacts it, if the library allows. */
static HtmxResponse *
handle_remove(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeTimelineItem *item;
	LatticeChatController *controller;
	const gchar *room_id;
	g_autofree gchar *reason = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	item = request_item(self, request, &room_id);
	reason = request_reason(request, &ok);
	controller = room_id != NULL ? lattice_app_get_chat_controller(self->app, room_id) : NULL;
	if (item == NULL || controller == NULL || !ok)
		return lattice_web_not_found();
	if (!lattice_chat_controller_redact(controller, lattice_timeline_item_get_event_id(item), reason, &error))
		return lattice_web_html(render_message(self, room_id, item, error->message));
	return lattice_web_html(lattice_web_render_chat(self, room_id, NULL, NULL, "Removed."));
}

/* ── attachments ─────────────────────────────────────────────────────── */

/*
 * safe_name:
 *
 * A file name from the browser made harmless as one path component: no
 * directory, no control character, no leading dot, at most 80
 * characters, never empty.
 */
static gchar *
safe_name(
	const gchar *name
){
	const gchar *base;
	GString *out;
	const gchar *p;

	if (name == NULL || !g_utf8_validate(name, -1, NULL))
		name = "";
	base = strrchr(name, '/');
	base = base != NULL ? base + 1 : name;
	if (strrchr(base, '\\') != NULL)
		base = strrchr(base, '\\') + 1;
	out = g_string_new(NULL);
	for (p = base; *p != '\0' && g_utf8_strlen(out->str, -1) < 80; p = g_utf8_next_char(p))
	{
		gunichar c = g_utf8_get_char(p);

		if (c < 0x20 || c == 0x7f || c == ':' || (out->len == 0 && c == '.'))
			g_string_append_c(out, '_');
		else
			g_string_append_unichar(out, c);
	}
	if (out->len == 0 || g_strcmp0(out->str, "_") == 0)
		g_string_assign(out, "upload");
	return g_string_free(out, FALSE);
}

typedef struct
{
	HtmxResponse      *deferred;   /* owned */
	LatticeWebBackend *self;       /* ref */
	gchar             *room_id;
	gchar             *thread;
	gchar             *caption;
	gchar             *name;
	GBytes            *bytes;      /* the file */
	gchar             *dir;        /* written: the private directory */
	gchar             *path;       /* and the file in it */
	gchar             *sid;        /* the browser session that sent it */
	gboolean           asking;     /* waits for "Send anyway"; not agreed: wiped */
} UploadJob;

/* The file will not be sent: its directory is wiped now. */
static void
wipe_upload(
	UploadJob *job
){
	guint at;

	if (g_ptr_array_find_with_equal_func(job->self->upload_dirs, job->dir, g_str_equal, &at))
		g_ptr_array_remove_index(job->self->upload_dirs, at);
	lattice_file_wipe_dir_async(job->dir, NULL, NULL, NULL);
}

static void
upload_job_free(
	UploadJob *job
){
	if (job->asking)
		wipe_upload(job);
	g_free(job->sid);
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->room_id);
	g_free(job->thread);
	g_free(job->caption);
	g_free(job->name);
	g_clear_pointer(&job->bytes, g_bytes_unref);
	g_free(job->dir);
	g_free(job->path);
	g_free(job);
}

/* The line under the form (with @notice) and the timeline. */
static void
upload_answer(
	UploadJob   *job,
	const gchar *notice
){
	g_autoptr(HtmxResponse) response = lattice_web_upload_answer(job->self, job->room_id, job->thread, notice, NULL);

	lattice_web_complete(job->self, job->deferred, response);
	upload_job_free(job);
}

/* worker thread: the bytes into a 0600 file of a fresh 0700 directory */
static void
write_upload(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	UploadJob *job = data;
	GError *error = NULL;
	gconstpointer bytes;
	gsize size;

	(void)source;
	(void)cancellable;
	job->dir = lattice_file_make_private_dir("lattice-upload", &error);
	if (job->dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	job->path = g_build_filename(job->dir, job->name, NULL);
	bytes = g_bytes_get_data(job->bytes, &size);
	if (!g_file_set_contents_full(job->path, bytes, (gssize)size, G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
	{
		lattice_file_wipe_dir(job->dir);
		g_clear_pointer(&job->dir, g_free);
		g_task_return_error(task, error);
		return;
	}
	g_task_return_boolean(task, TRUE);
}

static HtmxResponse *send_upload_again(LatticeWebBackend *self, HtmxRequest *request, const gchar *room_id,
                                       const gchar *thread, const gchar *sid, gboolean agreed, gpointer data);

static void
on_upload_sent(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	UploadJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	g_autoptr(HtmxResponse) deferred = NULL;
	g_autoptr(LatticeWebBackend) self = NULL;
	g_autofree gchar *room_id = NULL;
	g_autofree gchar *thread = NULL;
	g_autofree gchar *asks = NULL;

	if (lattice_chat_controller_send_file_finish(LATTICE_CHAT_CONTROLLER(source), result, &error))
	{
		upload_answer(job, NULL);
		return;
	}
	if (job->self->app == NULL || lattice_web_needs_gate(job->self) ||
	    !g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		/* refused (an image that cannot be parsed, too large): wipe it now */
		wipe_upload(job);
		upload_answer(job, error->message);
		return;
	}
	/* somebody's session is not verified: the file waits with the question,
	 * which owns the job from here on (and wipes the file if nobody agrees) */
	self = g_object_ref(job->self);
	deferred = g_steal_pointer(&job->deferred);
	room_id = g_strdup(job->room_id);
	thread = g_strdup(job->thread);
	job->asking = TRUE;
	asks = lattice_web_confirm_ask(self, job->sid, room_id, thread, "upload", error, send_upload_again, job,
	                               (GDestroyNotify)upload_job_free);
	response = lattice_web_upload_answer(self, room_id, thread, asks == NULL ? error->message : NULL, asks);
	lattice_web_complete(self, deferred, response);
}

/* "Send anyway" for a file: the copy that waited (@data, an UploadJob). */
static HtmxResponse *
send_upload_again(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	UploadJob *asked = data;
	UploadJob *job = g_new0(UploadJob, 1);

	(void)request;
	if (agreed)
		lattice_web_confirm_agree(self, room_id, thread);
	/* the question lets go of the file: it is this job's now */
	asked->asking = FALSE;
	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->thread = g_strdup(thread);
	job->sid = g_strdup(sid);
	job->caption = g_steal_pointer(&asked->caption);
	job->name = g_steal_pointer(&asked->name);
	job->dir = g_steal_pointer(&asked->dir);
	job->path = g_steal_pointer(&asked->path);
	lattice_chat_controller_send_attachment_async(lattice_web_controller_for(self, room_id, thread), job->path,
	                                              job->caption, NULL, on_upload_sent, job);
	return g_object_ref(job->deferred);
}

static void
on_upload_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	UploadJob *job = user_data;
	g_autoptr(GError) error = NULL;
	LatticeChatController *controller;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		upload_answer(job, error->message);
		return;
	}
	g_clear_pointer(&job->bytes, g_bytes_unref);
	controller = lattice_web_controller_for(job->self, job->room_id, job->thread);
	if (controller == NULL)
	{
		lattice_file_wipe_dir_async(job->dir, NULL, NULL, NULL);
		upload_answer(job, "The room is gone.");
		return;
	}
	/* the upload may read the file later (and a retry again): the
	 * directory stays until the frontend ends */
	g_ptr_array_add(job->self->upload_dirs, g_strdup(job->dir));
	lattice_chat_controller_send_attachment_async(controller, job->path, job->caption, NULL, on_upload_sent, job);
}

/*
 * handle_upload:
 *
 * POST /upload (multipart: room, thread, caption, file): the server's
 * upload limit first, then the file goes to a private file on a worker
 * thread and to the library, which strips metadata and refuses what it
 * cannot parse.  Answers with the line under the form (the refusal) and
 * the timeline, never with the composer: lattice_web_upload_answer().
 */
static HtmxResponse *
handle_upload(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *type;
	GBytes *body;
	g_autoptr(GPtrArray) files = NULL;
	g_autoptr(GHashTable) fields = NULL;
	g_autoptr(GError) error = NULL;
	const HtmxUploadedFile *file = NULL;
	const gchar *room_id;
	const gchar *thread = NULL;
	const gchar *caption;
	UploadJob *job;
	gsize size;
	guint i;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	type = htmx_request_get_content_type(request);
	body = htmx_request_get_body_bytes(request);
	if (type == NULL || !g_str_has_prefix(type, "multipart/form-data") || body == NULL)
		return lattice_web_not_found();
	files = htmx_uploaded_file_parse_multipart(type, body, &fields, &error);
	if (files == NULL)
		return lattice_web_not_found();
	room_id = lattice_web_valid_id(g_hash_table_lookup(fields, "room"));
	if (room_id == NULL || self->rooms == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return lattice_web_not_found();
	if (lattice_web_valid_id(g_hash_table_lookup(fields, "thread")) != NULL &&
	    lattice_app_get_thread_timeline(self->app, room_id, g_hash_table_lookup(fields, "thread")) != NULL)
		thread = g_hash_table_lookup(fields, "thread");
	caption = g_hash_table_lookup(fields, "caption");
	if (caption != NULL && (strlen(caption) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(caption, -1, NULL)))
		return lattice_web_not_found();
	for (i = 0; i < files->len && file == NULL; i++)
	{
		const HtmxUploadedFile *f = g_ptr_array_index(files, i);

		if (g_strcmp0(htmx_uploaded_file_get_field_name(f), "file") == 0)
			file = f;
	}
	if (file == NULL || htmx_uploaded_file_get_size(file) == 0)
		return lattice_web_upload_answer(self, room_id, thread, "Choose a file to send.", NULL);
	size = htmx_uploaded_file_get_size(file);
	/* the server's limit first: nothing is written for a file it refuses */
	if (!lattice_media_check_upload_size(size, lattice_app_get_upload_limit(self->app), &error) ||
	    !lattice_media_check_upload_size(size, self->max_upload, &error))
		return lattice_web_upload_answer(self, room_id, thread, error->message, NULL);

	job = g_new0(UploadJob, 1);
	job->sid = lattice_web_request_sid(self, request);
	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->thread = g_strdup(thread);
	job->caption = (caption != NULL && *caption != '\0') ? g_strdup(caption) : NULL;
	job->name = safe_name(htmx_uploaded_file_get_filename(file));
	/* a GBytes, not a pointer to the content: g_bytes_new() would take it
	 * without a warning and copy the memory behind the object instead */
	job->bytes = g_bytes_ref(htmx_uploaded_file_get_data(file));
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_upload_written, job);

		g_task_set_task_data(task, job, NULL);
		g_task_run_in_thread(task, write_upload);
	}
	return g_object_ref(job->deferred);
}

/* ── polls ───────────────────────────────────────────────────────────── */

/* What somebody filled the poll form with. */
typedef struct
{
	gchar *question;
	gchar *answers;       /* one per line */
	gchar *max;           /* as typed */
	gboolean undisclosed;
} PollDraft;

static void
poll_draft_free(
	PollDraft *draft
){
	g_free(draft->question);
	g_free(draft->answers);
	g_free(draft->max);
	g_free(draft);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(PollDraft, poll_draft_free)

/* A copy of @draft. */
static PollDraft *
poll_draft_copy(
	const PollDraft *draft
){
	PollDraft *copy = g_new0(PollDraft, 1);

	copy->question = g_strdup(draft->question);
	copy->answers = g_strdup(draft->answers);
	copy->max = g_strdup(draft->max);
	copy->undisclosed = draft->undisclosed;
	return copy;
}

/*
 * render_poll_form:
 *
 * The poll form for @room_id, with @notice or the question @asks (HTML
 * from lattice_web_confirm_ask()).  @draft: what was typed before, so a
 * refused poll is corrected, not written again.
 */
static gchar *
render_poll_form(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const PollDraft   *draft,
	const gchar       *notice,
	const gchar       *asks
){
	HtmxForm *form = hx_form("/poll/create", "#chat", room_id, NULL);
	HtmxDiv *part = htmx_div_new();
	HtmxLabel *wrap;
	HtmxInput *question = htmx_input_new(HTMX_INPUT_TEXT);
	HtmxTextarea *answers = htmx_textarea_new_with_name("answers");
	HtmxSelect *kind = htmx_select_new_with_name("kind");
	HtmxInput *max = htmx_input_new(HTMX_INPUT_NUMBER);

	dress(part, "poll-page", NULL);
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));
	if (asks != NULL)
	{
		HtmxDiv *holder = htmx_div_new();

		/* our own markup, built through htmx-glib */
		htmx_node_set_html_content(HTMX_NODE(holder), asks);
		adopt(part, holder);
	}
	dress(form, "poll-form", NULL);
	htmx_input_set_name(question, "question");
	htmx_input_set_required(question, TRUE);
	if (draft != NULL)
		htmx_input_set_value(question, draft->question);
	htmx_element_set_attribute(HTMX_ELEMENT(question), "maxlength", "1000");
	wrap = htmx_label_new();
	adopt(wrap, span("field-label", "Question"));
	adopt(wrap, question);
	adopt(form, wrap);
	htmx_textarea_set_rows(answers, 5);
	htmx_element_set_attribute(HTMX_ELEMENT(answers), "maxlength", "8000");
	htmx_textarea_set_placeholder(answers, "One answer per line");
	if (draft != NULL)
		dress(answers, NULL, draft->answers);
	wrap = htmx_label_new();
	adopt(wrap, span("field-label", "Answers"));
	adopt(wrap, answers);
	adopt(form, wrap);
	adopt(kind, htmx_option_new_with_value("disclosed", "Everyone sees the results while voting"));
	{
		HtmxOption *later = htmx_option_new_with_value("undisclosed", "Results when the poll ends");

		if (draft != NULL && draft->undisclosed)
			htmx_element_set_attribute(HTMX_ELEMENT(later), "selected", "selected");
		adopt(kind, later);
	}
	wrap = htmx_label_new();
	adopt(wrap, span("field-label", "Results"));
	adopt(wrap, kind);
	adopt(form, wrap);
	htmx_input_set_name(max, "max");
	htmx_input_set_value(max, draft != NULL && draft->max != NULL ? draft->max : "1");
	htmx_element_set_attribute(HTMX_ELEMENT(max), "min", "1");
	htmx_element_set_attribute(HTMX_ELEMENT(max), "max", "20");
	wrap = htmx_label_new();
	adopt(wrap, span("field-label", "Answers each person may pick"));
	adopt(wrap, max);
	adopt(form, wrap);
	adopt(form, submit("Create poll", "suggested"));
	adopt(part, form);
	return lattice_web_render_pane(self, "poll-page", "New poll", room_id, finish(part));
}

/* GET /poll/new?room=ID */
static HtmxResponse *
handle_poll_new(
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
	if (room_id == NULL)
		return lattice_web_not_found();
	return lattice_web_html(render_poll_form(self, room_id, NULL, NULL, NULL));
}

/*
 * create_poll:
 *
 * Sends the poll @data (a PollDraft) into @room_id, for POST /poll/create
 * and for its "Send anyway" (LatticeWebSendAgain); refused, the form
 * comes back as it was filled in.
 */
static HtmxResponse *
create_poll(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	const PollDraft *draft = data;
	LatticeChatController *controller = lattice_app_get_chat_controller(self->app, room_id);
	g_auto(GStrv) lines = NULL;
	g_autoptr(GPtrArray) kept = g_ptr_array_new();
	g_autoptr(GError) error = NULL;
	g_autofree gchar *asks = NULL;
	guint64 max = 1;
	guint i;

	(void)request;
	(void)thread;
	if (draft->max != NULL && !g_ascii_string_to_unsigned(draft->max, 10, 1, MAX_POLL_ANSWERS, &max, NULL))
		return lattice_web_html(render_poll_form(self, room_id, draft, "Pick between 1 and 20 answers each.", NULL));
	lines = g_strsplit(draft->answers, "\n", MAX_POLL_ANSWERS + 1);
	for (i = 0; lines[i] != NULL; i++)
	{
		g_strstrip(lines[i]);
		if (*lines[i] != '\0')
			g_ptr_array_add(kept, lines[i]);
	}
	g_ptr_array_add(kept, NULL);
	if (agreed)
		lattice_web_confirm_agree(self, room_id, NULL);
	if (lattice_chat_controller_send_poll(controller, draft->question, (const gchar * const *)kept->pdata,
	                                      draft->undisclosed ? LATTICE_POLL_KIND_UNDISCLOSED : LATTICE_POLL_KIND_DISCLOSED,
	                                      (guint)max, &error))
		return lattice_web_html(lattice_web_render_chat(self, room_id, NULL, NULL, "Poll created."));
	asks = lattice_web_confirm_ask(self, sid, room_id, NULL, "page", error, create_poll, poll_draft_copy(draft),
	                               (GDestroyNotify)poll_draft_free);
	return lattice_web_html(render_poll_form(self, room_id, draft, asks == NULL ? error->message : NULL, asks));
}

/*
 * handle_poll_create:
 *
 * POST /poll/create (room, question, answers: one per line, kind,
 * max): lattice_chat_controller_send_poll(), which validates the rest.
 */
static HtmxResponse *
handle_poll_create(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *question;
	const gchar *answers;
	const gchar *max;
	g_autoptr(PollDraft) draft = NULL;
	g_autofree gchar *sid = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	controller = room_id != NULL ? lattice_app_get_chat_controller(self->app, room_id) : NULL;
	question = lattice_web_param(request, "question");
	answers = lattice_web_param(request, "answers");
	if (controller == NULL || question == NULL || answers == NULL || strlen(question) > MAX_REASON ||
	    strlen(answers) > 8000 || !g_utf8_validate(question, -1, NULL) || !g_utf8_validate(answers, -1, NULL))
		return lattice_web_not_found();
	max = lattice_web_param(request, "max");
	draft = g_new0(PollDraft, 1);
	draft->question = g_strdup(question);
	draft->answers = g_strdup(answers);
	/* shown again in the form: a short text, or none */
	draft->max = (max != NULL && strlen(max) <= 16 && g_utf8_validate(max, -1, NULL)) ? g_strdup(max) : NULL;
	draft->undisclosed = g_strcmp0(lattice_web_param(request, "kind"), "undisclosed") == 0;
	sid = lattice_web_request_sid(self, request);
	return create_poll(self, request, room_id, NULL, sid, FALSE, draft);
}

/* ── export ──────────────────────────────────────────────────────────── */

/* The export form; @asked: the library wants the plaintext agreement. */
static gchar *
render_export(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *notice,
	const gchar       *download_id,
	const gchar       *filename
){
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);
	HtmxDiv *part = htmx_div_new();
	HtmxForm *form = hx_form("/export", "#chat", room_id, NULL);
	HtmxSelect *format = htmx_select_new_with_name("format");
	HtmxLabel *wrap = htmx_label_new();

	dress(part, "export-page", NULL);
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), download_id != NULL ? "composer-notice" : "warning", notice));
	if (download_id != NULL)
	{
		g_autofree gchar *url = lattice_web_url_with("/export/download", "id", download_id);
		HtmxA *get = htmx_a_new_with_href(url);

		/* a plain link: the browser saves the attachment */
		htmx_element_set_attribute(HTMX_ELEMENT(get), "download", filename != NULL ? filename : "export");
		dress(get, "button-link", "Download (once)");
		adopt(part, get);
	}
	adopt(format, htmx_option_new_with_value("org", "org-mode"));
	adopt(format, htmx_option_new_with_value("json", "JSON"));
	adopt(format, htmx_option_new_with_value("html", "HTML"));
	adopt(format, htmx_option_new_with_value("text", "Plain text (one line per message)"));
	adopt(wrap, span("field-label", "Format"));
	adopt(wrap, format);
	adopt(form, wrap);
	{
		HtmxLabel *state = htmx_label_new();
		HtmxInput *box = htmx_input_new(HTMX_INPUT_CHECKBOX);

		htmx_input_set_name(box, "state");
		htmx_input_set_value(box, "1");
		adopt(state, box);
		adopt(state, span(NULL, " include joins, renames and other changes"));
		adopt(form, state);
	}
	if (room != NULL && lattice_room_export_needs_confirmation(room))
	{
		HtmxLabel *agree = htmx_label_new();
		HtmxInput *box = htmx_input_new(HTMX_INPUT_CHECKBOX);

		adopt(form, dress(htmx_p_new(), "warning",
		                  "This room is end-to-end encrypted. The export is plain text: anyone who can read the "
		                  "file can read these messages."));
		htmx_input_set_name(box, "confirmed");
		htmx_input_set_value(box, "1");
		adopt(agree, box);
		adopt(agree, span(NULL, " I understand: export the messages as plain text"));
		adopt(form, agree);
	}
	adopt(form, submit("Export", "suggested"));
	adopt(part, form);
	{
		g_autofree gchar *title = g_strdup_printf("Export %s", room_name(self, room_id));

		return lattice_web_render_pane(self, "export-page", title, room_id, finish(part));
	}
}

/* GET /export?room=ID */
static HtmxResponse *
handle_export_page(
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
	if (room_id == NULL || lattice_app_get_room(self->app, room_id) == NULL)
		return lattice_web_not_found();
	return lattice_web_html(render_export(self, room_id, NULL, NULL, NULL));
}

typedef struct
{
	HtmxResponse         *deferred;   /* owned */
	LatticeWebBackend    *self;       /* ref */
	gchar                *room_id;
	LatticeRoom          *room;       /* ref */
	LatticeExportFormat   format;
	LatticeExportOptions *options;    /* ref */
	ExportReady          *ready;      /* owned until it is offered */
} ExportJob;

static void
export_job_free(
	ExportJob *job
){
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->room_id);
	g_clear_object(&job->room);
	g_clear_object(&job->options);
	if (job->ready != NULL)
		export_ready_free(job->ready);
	g_free(job);
}

static void on_exported(GObject *source, GAsyncResult *result, gpointer user_data);

/* worker thread: the export's private 0700 directory */
static void
make_export_dir(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ExportJob *job = data;
	GError *error = NULL;

	(void)source;
	(void)cancellable;
	job->ready->dir = lattice_file_make_private_dir("lattice-export", &error);
	if (job->ready->dir == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	job->ready->path = g_build_filename(job->ready->dir, "export", NULL);
	g_task_return_boolean(task, TRUE);
}

/* The directory is there: the export writes into it (on its own thread). */
static void
on_export_dir(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ExportJob *job = user_data;
	g_autoptr(GError) error = NULL;

	(void)source;
	if (!g_task_propagate_boolean(G_TASK(result), &error))
	{
		g_autoptr(HtmxResponse) response = lattice_web_html(render_export(job->self, job->room_id, error->message,
		                                                                  NULL, NULL));

		lattice_web_complete(job->self, job->deferred, response);
		export_job_free(job);
		return;
	}
	lattice_room_export_async(job->room, job->format, job->ready->path, job->options, NULL, on_exported, job);
}

static void
on_exported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ExportJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	guint n = 0;

	if (!lattice_room_export_finish(LATTICE_ROOM(source), result, &n, &error))
		response = lattice_web_html(render_export(job->self, job->room_id, error->message, NULL, NULL));
	else
	{
		gchar *id = htmx_secret_new_hex(16);
		g_autofree gchar *done = g_strdup_printf("Exported %u events.", n);
		g_autofree gchar *filename = g_strdup(job->ready->filename);

		g_hash_table_insert(exports(job->self), g_strdup(id), g_steal_pointer(&job->ready));
		response = lattice_web_html(render_export(job->self, job->room_id, done, id, filename));
		htmx_secret_free(id);
	}
	lattice_web_complete(job->self, job->deferred, response);
	export_job_free(job);
}

/*
 * handle_export:
 *
 * POST /export (room, format, state, confirmed): an end-to-end
 * encrypted room is refused until the agreement is given (the library's
 * gate: LatticeExportOptions:confirmed).  The file is written into a
 * private directory (made here; mode 0700) and offered once.
 */
static HtmxResponse *
handle_export(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	LatticeRoom *room;
	LatticeExportFormat format;
	const gchar *room_id;
	g_autoptr(LatticeExportOptions) options = NULL;
	gboolean confirmed;
	ExportJob *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	room = room_id != NULL ? lattice_app_get_room(self->app, room_id) : NULL;
	if (room == NULL || !lattice_export_format_from_string(lattice_web_param(request, "format"), &format))
		return lattice_web_not_found();
	confirmed = g_strcmp0(lattice_web_param(request, "confirmed"), "1") == 0;
	if (lattice_room_export_needs_confirmation(room) && !confirmed)
		return lattice_web_html(render_export(self, room_id,
		                                      "Tick the box first: the export of an encrypted room is plain text.",
		                                      NULL, NULL));
	options = lattice_export_options_new();
	lattice_export_options_set_include_media(options, FALSE);
	lattice_export_options_set_include_state(options, g_strcmp0(lattice_web_param(request, "state"), "1") == 0);
	lattice_export_options_set_confirmed(options, confirmed);
	job = g_new0(ExportJob, 1);
	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->room = g_object_ref(room);
	job->format = format;
	job->options = g_steal_pointer(&options);
	job->ready = g_new0(ExportReady, 1);
	job->ready->filename = lattice_room_export_suggest_filename(room, format);
	/* the private directory is made on a worker thread, then the export runs */
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_export_dir, job);

		g_task_set_task_data(task, job, NULL);
		g_task_run_in_thread(task, make_export_dir);
	}
	return g_object_ref(job->deferred);
}

typedef struct
{
	HtmxResponse *deferred;   /* owned */
	ExportReady  *ready;      /* owned: wiped when the download is served */
} DownloadJob;

static void
on_export_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	DownloadJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	gchar *contents = NULL;
	gsize length = 0;

	if (!g_file_load_contents_finish(G_FILE(source), result, &contents, &length, NULL, &error))
	{
		response = htmx_response_new_with_content("the export could not be read");
		htmx_response_set_status(response, 500);
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
	}
	else
	{
		g_autoptr(GBytes) bytes = g_bytes_new_take(contents, length);
		g_autofree gchar *disposition = lattice_web_attachment_disposition(job->ready->filename);

		response = htmx_response_new();
		htmx_response_set_bytes(response, bytes);
		htmx_response_set_status(response, 200);
		htmx_response_set_content_type(response, "application/octet-stream");
		htmx_response_add_header(response, "Content-Disposition", disposition);
	}
	htmx_response_complete(job->deferred, response);
	/* served (or not): the file goes */
	export_ready_free(job->ready);
	g_object_unref(job->deferred);
	g_free(job);
}

/*
 * handle_export_download:
 *
 * GET /export/download?id=ID: the export, as an attachment (never shown
 * inline), once; then its directory is wiped.
 */
static HtmxResponse *
handle_export_download(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *id;
	gpointer key = NULL;
	gpointer value = NULL;
	DownloadJob *job;
	g_autoptr(GFile) file = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	id = lattice_web_valid_id(htmx_request_get_query_param(request, "id"));
	if (id == NULL || !g_hash_table_steal_extended(exports(self), id, &key, &value))
		return lattice_web_not_found();
	g_free(key);
	job = g_new0(DownloadJob, 1);
	job->deferred = htmx_response_new_deferred();
	job->ready = value;
	file = g_file_new_for_path(job->ready->path);
	g_file_load_contents_async(file, NULL, on_export_read, job);
	return g_object_ref(job->deferred);
}

/*
 * lattice_web_actions_stop:
 *
 * The frontend ends: pinned lists let go, exports not downloaded and
 * upload directories wiped (on the I/O thread).
 */
void
lattice_web_actions_stop(
	LatticeWebBackend *self
){
	GHashTableIter iter;
	gpointer value;
	guint i;

	g_hash_table_iter_init(&iter, self->pins);
	while (g_hash_table_iter_next(&iter, NULL, &value))
		g_signal_handlers_disconnect_by_data(lattice_pinned_messages_get_items(LATTICE_PINNED_MESSAGES(value)), self);
	g_hash_table_remove_all(self->pins);
	/* each ExportReady wipes its directory as it goes */
	g_hash_table_remove_all(exports(self));
	for (i = 0; i < self->upload_dirs->len; i++)
		lattice_file_wipe_dir_async(g_ptr_array_index(self->upload_dirs, i), NULL, NULL, NULL);
	g_ptr_array_set_size(self->upload_dirs, 0);
}

/*
 * lattice_web_actions_register:
 *
 * The message action, pin, forward, copy, source, report, remove,
 * upload, poll and export routes.
 */
void
lattice_web_actions_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/message", handle_message, self);
	htmx_router_post(router, "/pin", handle_pin, self);
	htmx_router_post(router, "/retry-decrypt", handle_retry_decrypt, self);
	htmx_router_get(router, "/pins", handle_pins, self);
	htmx_router_get(router, "/forward", handle_forward_page, self);
	htmx_router_post(router, "/forward", handle_forward, self);
	htmx_router_get(router, "/copy", handle_copy, self);
	htmx_router_get(router, "/source", handle_source, self);
	htmx_router_post(router, "/report", handle_report, self);
	htmx_router_post(router, "/remove", handle_remove, self);
	htmx_router_post(router, "/upload", handle_upload, self);
	htmx_router_get(router, "/poll/new", handle_poll_new, self);
	htmx_router_post(router, "/poll/create", handle_poll_create, self);
	htmx_router_get(router, "/export", handle_export_page, self);
	htmx_router_post(router, "/export", handle_export, self);
	htmx_router_get(router, "/export/download", handle_export_download, self);
}
