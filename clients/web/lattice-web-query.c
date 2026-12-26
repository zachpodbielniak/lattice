/* lattice-web-query.c - the query pane and quick search in the browser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * /query drives one LatticeQueryPane (src/query/): its text, Run and
 * Cancel, the history (older, newer), Save (search.saved), Pin to
 * dashboard; the result as a table, or as the library's SVG chart when
 * the query asks for one.  A query runs on the engine's own thread; the
 * pane's "changed" pushes a "query" event and the result part re-fetches.
 * Every result row that names a message opens the room at it
 * (lattice_app_reveal_event_async()).
 *
 * The quick search box (/query/quick) turns plain words into a query
 * with lattice_query_quick_to_lql() and shows the first few matches; a
 * newer search cancels the older one.  Nothing typed is ever run as
 * anything but a query, and only `src/query/` speaks LQL.
 */

#include "lattice-web-private.h"

#include <string.h>

#define dress lattice_web_dress
#define adopt lattice_web_adopt
#define span lattice_web_span
#define finish lattice_web_finish

/* ── the pane object ─────────────────────────────────────────────────── */

static void
on_query_changed(
	LatticeQueryPane *pane,
	gpointer          user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)pane;
	self->query_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* The one query pane of this frontend, made on first use. */
static LatticeQueryPane *
query_pane(
	LatticeWebBackend *self
){
	if (self->query == NULL)
	{
		self->query = lattice_query_pane_new(lattice_app_get_query_engine(self->app));
		g_signal_connect(self->query, "changed", G_CALLBACK(on_query_changed), self);
	}
	return self->query;
}

/* ── opening a message ───────────────────────────────────────────────── */

typedef struct
{
	HtmxResponse      *deferred;   /* owned */
	LatticeWebBackend *self;       /* ref */
	gchar             *room_id;
	gchar             *event_id;
} OpenJob;

static void
open_job_free(
	OpenJob *job
){
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->room_id);
	g_free(job->event_id);
	g_free(job);
}

/* The history is loaded (or not): the room, scrolled to the message. */
static void
on_revealed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	OpenJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	g_autofree gchar *chat = NULL;
	g_autofree gchar *rooms = NULL;
	gint at;

	at = lattice_app_reveal_event_finish(LATTICE_APP(source), result, &error);
	g_free(job->self->focus_event);
	job->self->focus_event = (at >= 0) ? g_strdup(job->event_id) : NULL;
	chat = lattice_web_render_chat(job->self, job->room_id, NULL, NULL,
	                               at >= 0 ? NULL : "That message could not be loaded.");
	rooms = lattice_web_render_rooms(job->self, job->room_id, TRUE);
	response = lattice_web_html(g_strconcat(chat, rooms, NULL));
	lattice_web_complete(job->self, job->deferred, response);
	open_job_free(job);
}

/**
 * lattice_web_open_event:
 * @self: the backend
 * @room_id: a room
 * @event_id: a message in it
 *
 * The chat pane of @room_id at @event_id: older history is loaded until
 * the message is in the timeline (lattice_app_reveal_event_async()), and
 * the page scrolls to it.  A room the account does not hold is 404.
 *
 * Returns: (transfer full): the (deferred) answer
 */
HtmxResponse *
lattice_web_open_event(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
){
	OpenJob *job;

	if (lattice_web_valid_id(room_id) == NULL || lattice_web_valid_id(event_id) == NULL || self->rooms == NULL ||
	    lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return lattice_web_not_found();
	lattice_app_open_room(self->app, room_id);
	job = g_new0(OpenJob, 1);
	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->event_id = g_strdup(event_id);
	lattice_app_reveal_event_async(self->app, room_id, event_id, 0, htmx_response_get_cancellable(job->deferred),
	                               on_revealed, job);
	return g_object_ref(job->deferred);
}

/* ── rendering ───────────────────────────────────────────────────────── */

/* The button that opens a result row's message. */
static HtmxButton *
open_button(
	const gchar *room_id,
	const gchar *event_id
){
	g_autofree gchar *vals = lattice_web_vals("room", room_id, "event", event_id, NULL);

	return lattice_web_action_button("Open", "act", "/query/open", vals, "#chat", "Open the room at this message");
}

/* A result as a table: every column, at most LATTICE_WEB_MAX_RESULT_ROWS rows. */
static HtmxNode *
result_table(
	LatticeQueryResult *result,
	guint               max_rows
){
	HtmxDiv *wrap = htmx_div_new();
	HtmxElement *table = HTMX_ELEMENT(htmx_table_new());
	HtmxElement *head = HTMX_ELEMENT(htmx_thead_new());
	HtmxElement *body = HTMX_ELEMENT(htmx_tbody_new());
	HtmxElement *tr = HTMX_ELEMENT(htmx_tr_new());
	guint columns = lattice_query_result_get_n_columns(result);
	guint rows = lattice_query_result_get_n_rows(result);
	guint r;
	guint c;

	dress(wrap, "widget-table-wrap", NULL);
	dress(table, "widget-table query-table", NULL);
	for (c = 0; c < columns; c++)
		adopt(tr, dress(htmx_th_new(), NULL, lattice_query_result_get_column_name(result, c)));
	adopt(tr, dress(htmx_th_new(), "sr-only", "Open"));
	adopt(head, tr);
	adopt(table, head);
	for (r = 0; r < MIN(rows, max_rows); r++)
	{
		const gchar *room_id = lattice_query_result_get_row_room_id(result, r);
		const gchar *event_id = lattice_query_result_get_row_event_id(result, r);
		HtmxElement *td;

		tr = HTMX_ELEMENT(htmx_tr_new());
		for (c = 0; c < columns; c++)
		{
			const gchar *cell = lattice_query_result_is_null(result, r, c) ? "" : lattice_query_result_get_cell(result,
			                                                                                                  r, c);

			adopt(tr, dress(htmx_td_new(), NULL, cell != NULL ? cell : ""));
		}
		td = HTMX_ELEMENT(htmx_td_new());
		if (room_id != NULL && event_id != NULL)
			adopt(td, open_button(room_id, event_id));
		adopt(tr, td);
		adopt(body, tr);
	}
	adopt(table, body);
	adopt(wrap, table);
	if (rows > max_rows)
	{
		g_autofree gchar *more = g_strdup_printf("%u more rows not shown", rows - max_rows);

		adopt(wrap, dress(htmx_p_new(), "dim", more));
	}
	return HTMX_NODE(wrap);
}

/* #query-result: the state, the error or the result (table or chart). */
static HtmxDiv *
result_part(
	LatticeWebBackend *self
){
	LatticeQueryPane *pane = query_pane(self);
	LatticeQueryResult *result = lattice_query_pane_get_result(pane);
	LatticeQueryPaneState state = lattice_query_pane_get_state(pane);
	g_autofree gchar *status = lattice_query_pane_get_status(pane);
	HtmxDiv *part = htmx_div_new();

	htmx_element_set_id(HTMX_ELEMENT(part), "query-result");
	dress(part, state == LATTICE_QUERY_PANE_RUNNING ? "query-result running" : "query-result", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-get", "/query?part=1");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-trigger", "lattice-refresh");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "aria-live", "polite");
	htmx_element_set_attribute(HTMX_ELEMENT(part), "data-state",
	                           state == LATTICE_QUERY_PANE_RUNNING ? "running"
	                           : state == LATTICE_QUERY_PANE_DONE ? "done"
	                           : state == LATTICE_QUERY_PANE_ERROR ? "error" : "idle");
	if (status != NULL && *status != '\0')
		adopt(part, dress(htmx_p_new(), "query-status dim", status));
	if (state == LATTICE_QUERY_PANE_ERROR && lattice_query_pane_get_error(pane) != NULL)
		adopt(part, dress(htmx_pre_new(), "error query-error", lattice_query_pane_get_error(pane)));
	if (state == LATTICE_QUERY_PANE_DONE && result != NULL)
	{
		if (lattice_query_result_get_warning(result) != NULL)
			adopt(part, dress(htmx_p_new(), "warning", lattice_query_result_get_warning(result)));
		if (lattice_query_result_get_chart_kind(result) != NULL)
		{
			g_autoptr(LatticeWidgetData) chart = lattice_widget_data_new_from_query_result(result, "chart");
			g_autofree gchar *html = lattice_web_render_widget(self, chart, NULL, NULL, NULL);
			HtmxDiv *holder = htmx_div_new();

			/* our own rendering: the library's SVG and escaped text */
			htmx_node_set_html_content(HTMX_NODE(holder), html);
			dress(holder, "query-chart", NULL);
			adopt(part, holder);
		}
		adopt(part, result_table(result, LATTICE_WEB_MAX_RESULT_ROWS));
	}
	return part;
}

/* A button in the editor: posts the form (its text rides along) to @action. */
static HtmxButton *
editor_button(
	const gchar *label,
	const gchar *action,
	const gchar *target,
	const gchar *cls
){
	HtmxButton *b = htmx_button_new_with_label(label);

	htmx_button_set_button_type(b, HTMX_BUTTON_BUTTON);
	if (cls != NULL)
		htmx_element_add_class(HTMX_ELEMENT(b), cls);
	htmx_element_set_attribute(HTMX_ELEMENT(b), "hx-post", action);
	htmx_element_set_attribute(HTMX_ELEMENT(b), "hx-target", target);
	htmx_element_set_attribute(HTMX_ELEMENT(b), "hx-swap", "outerHTML");
	htmx_element_set_attribute(HTMX_ELEMENT(b), "hx-include", "#query-form");
	return b;
}

/**
 * lattice_web_render_query:
 * @self: the backend
 * @pane: %TRUE for the whole chat pane, %FALSE for #query only
 * @notice: (nullable): a line saying what happened (saved, pinned)
 *
 * The query pane: the text (an LQL query, or quick-search words), Run,
 * Cancel, Older and Newer (the history), Save under a name, Pin to the
 * dashboard, the saved queries; and the result part, which follows the
 * pane's state.
 *
 * Returns: (transfer full): the HTML
 */
gchar *
lattice_web_render_query(
	LatticeWebBackend *self,
	gboolean           pane,
	const gchar       *notice
){
	LatticeQueryPane *q = query_pane(self);
	LatticeQueryEngine *engine = lattice_app_get_query_engine(self->app);
	HtmxDiv *part = htmx_div_new();
	HtmxForm *form = htmx_form_new();
	HtmxTextarea *text = htmx_textarea_new_with_name("q");
	HtmxDiv *buttons = htmx_div_new();
	const gchar *current = lattice_query_pane_get_text(q);

	htmx_element_set_id(HTMX_ELEMENT(part), "query");
	dress(part, "query-pane", NULL);
	if (notice != NULL)
		adopt(part, dress(htmx_p_new(), "composer-notice", notice));

	/* the editor: Run is the form's submit */
	htmx_element_set_id(HTMX_ELEMENT(form), "query-form");
	dress(form, "query-form", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-post", "/query/run");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-target", "#query");
	htmx_element_set_attribute(HTMX_ELEMENT(form), "hx-swap", "outerHTML");
	htmx_textarea_set_rows(text, 4);
	htmx_element_set_id(HTMX_ELEMENT(text), "query-text");
	htmx_textarea_set_placeholder(text, "Words to find (from:alice in:#room has:file since:7d), or an LQL query");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "aria-label", "Query");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "maxlength", "16384");
	htmx_element_set_attribute(HTMX_ELEMENT(text), "spellcheck", "false");
	if (current != NULL)
		htmx_node_set_text_content(HTMX_NODE(text), current);
	adopt(form, text);
	dress(buttons, "query-buttons", NULL);
	{
		HtmxButton *run = htmx_button_new_with_label("Run");

		htmx_button_set_button_type(run, HTMX_BUTTON_SUBMIT);
		htmx_element_add_class(HTMX_ELEMENT(run), "suggested");
		adopt(buttons, run);
	}
	adopt(buttons, editor_button("Cancel", "/query/cancel", "#query-result", NULL));
	{
		HtmxButton *older = editor_button("\xe2\x86\x91 Older", "/query/history", "#query", NULL);
		HtmxButton *newer = editor_button("\xe2\x86\x93 Newer", "/query/history", "#query", NULL);

		htmx_element_set_attribute(HTMX_ELEMENT(older), "hx-vals", "{\"dir\":\"prev\"}");
		htmx_element_set_attribute(HTMX_ELEMENT(newer), "hx-vals", "{\"dir\":\"next\"}");
		adopt(buttons, older);
		adopt(buttons, newer);
	}
	{
		HtmxInput *name = htmx_input_new(HTMX_INPUT_TEXT);

		htmx_input_set_name(name, "name");
		htmx_element_set_attribute(HTMX_ELEMENT(name), "maxlength", "64");
		htmx_element_set_attribute(HTMX_ELEMENT(name), "placeholder", "Name (Save, Pin, Folder)");
		htmx_element_set_attribute(HTMX_ELEMENT(name), "aria-label", "Name for Save, Pin or Smart folder");
		adopt(buttons, name);
	}
	adopt(buttons, editor_button("Save", "/query/save", "#query", NULL));
	adopt(buttons, editor_button("\xf0\x9f\x93\x8c Pin to dashboard", "/query/pin", "#query", NULL));
	adopt(buttons, editor_button("Save as smart folder", "/query/folder", "#query", NULL));
	adopt(form, buttons);
	adopt(part, form);

	/* the result */
	adopt(part, result_part(self));

	/* the saved queries: each fills the editor */
	{
		g_autoptr(GPtrArray) saved = engine != NULL ? lattice_query_engine_get_saved(engine) : NULL;
		guint i;

		if (saved != NULL && saved->len > 0)
		{
			HtmxSection *card = htmx_section_new();
			HtmxUl *list = htmx_ul_new();

			dress(card, "card", NULL);
			adopt(card, dress(htmx_h3_new(), NULL, "Saved queries"));
			dress(list, "saved-queries", NULL);
			for (i = 0; i < saved->len; i++)
			{
				LatticeQueryCompletion *c = g_ptr_array_index(saved, i);
				g_autofree gchar *url = lattice_web_url_with("/query", "q",
				                                             lattice_query_completion_get_insert_text(c));
				HtmxLi *li = htmx_li_new();

				adopt(li, lattice_web_pane_link("/", url, "saved-query", lattice_query_completion_get_label(c)));
				adopt(li, dress(htmx_code_new(), "dim", lattice_query_completion_get_insert_text(c)));
				adopt(list, li);
			}
			adopt(card, list);
			adopt(part, card);
		}
	}
	if (!pane)
		return finish(part);
	return lattice_web_render_pane(self, "query-page", "Query", NULL, finish(part));
}

/* ── routes ──────────────────────────────────────────────────────────── */

/* The query text of a request ("q"), if it is UTF-8 of a sane size. */
static const gchar *
request_query(
	HtmxRequest *request
){
	const gchar *q = lattice_web_param(request, "q");

	if (q == NULL || strlen(q) > LATTICE_WEB_MAX_QUERY || !g_utf8_validate(q, -1, NULL))
		return NULL;
	return q;
}

/*
 * handle_query:
 *
 * GET /query[?q=TEXT][&room=ID][&part=1]: the pane (part=1: the result
 * part only).  q fills the editor (quick-search words become the query
 * lattice_query_quick_to_lql() makes, inside @room when given); nothing
 * runs until Run.  GET /query?folder=ID opens a smart folder as a click
 * on its row does in GTK: marked seen, its query in the editor and run
 * (an unknown id is a 404).
 */
static HtmxResponse *
handle_query(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *q;
	const gchar *room_id;
	const gchar *folder_id;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (g_strcmp0(htmx_request_get_query_param(request, "part"), "1") == 0)
	{
		HtmxDiv *part = result_part(self);

		return lattice_web_html(finish(part));
	}
	lattice_web_widgets_hide(self);
	/* a smart folder opens as GTK's does: seen now, its query run */
	folder_id = htmx_request_get_query_param(request, "folder");
	if (folder_id != NULL)
	{
		LatticeSmartFolders *folders = lattice_app_get_smart_folders(self->app);
		LatticeSmartFolder *folder = folders != NULL ? lattice_smart_folders_lookup(folders, folder_id) : NULL;

		if (folder == NULL)
			return lattice_web_not_found();
		lattice_smart_folders_mark_seen(folders, lattice_smart_folder_get_id(folder));
		lattice_query_pane_set_text(query_pane(self), lattice_smart_folder_get_query(folder));
		lattice_query_pane_run(query_pane(self));
		return lattice_web_html(lattice_web_render_query(self, TRUE, NULL));
	}
	q = request_query(request);
	room_id = lattice_web_request_room(self, request);
	if (q != NULL || room_id != NULL)
	{
		g_autofree gchar *lql = lattice_query_quick_to_lql(q != NULL ? q : "", room_id, NULL);

		lattice_query_pane_set_text(query_pane(self), lql != NULL ? lql : q);
	}
	return lattice_web_html(lattice_web_render_query(self, TRUE, NULL));
}

/*
 * handle_query_action:
 *
 * POST /query/run (q), /query/cancel, /query/history (dir=prev|next),
 * /query/save (q, name), /query/pin (q, name), /query/folder (q, name:
 * a smart folder, lattice_smart_folders_add()): what the editor's
 * buttons do, by the library.  Run answers with the whole pane (the
 * editor shows the query quick search made); the others with the part
 * they change.
 */
static HtmxResponse *
handle_query_action(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeQueryPane *q;
	HtmxResponse *gate;
	const gchar *path;
	const gchar *text;
	const gchar *name;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	q = query_pane(self);
	path = htmx_request_get_path(request);
	text = request_query(request);
	name = lattice_web_param(request, "name");
	if (name != NULL && (!g_utf8_validate(name, -1, NULL) || strlen(name) > 64))
		return lattice_web_not_found();
	if (g_strcmp0(path, "/query/cancel") == 0)
	{
		lattice_query_pane_cancel(q);
		return lattice_web_html(finish(result_part(self)));
	}
	if (g_strcmp0(path, "/query/history") == 0)
	{
		const gchar *dir = lattice_web_param(request, "dir");

		if (g_strcmp0(dir, "prev") == 0)
			(void)lattice_query_pane_history_previous(q);
		else if (g_strcmp0(dir, "next") == 0)
			(void)lattice_query_pane_history_next(q);
		else
			return lattice_web_not_found();
		return lattice_web_html(lattice_web_render_query(self, FALSE, NULL));
	}
	if (text == NULL)
		return lattice_web_not_found();
	if (g_strcmp0(path, "/query/run") == 0)
	{
		g_autofree gchar *lql = lattice_query_quick_to_lql(text, NULL, &error);

		if (lql == NULL)
		{
			lattice_query_pane_set_text(q, text);
			return lattice_web_html(lattice_web_render_query(self, FALSE, error->message));
		}
		lattice_query_pane_set_text(q, lql);
		lattice_query_pane_run(q);
		return lattice_web_html(lattice_web_render_query(self, FALSE, NULL));
	}
	lattice_query_pane_set_text(q, text);
	if (name == NULL || *name == '\0')
		notice = g_strdup("Give it a name first.");
	else if (g_strcmp0(path, "/query/save") == 0)
		notice = g_strdup(lattice_query_pane_save(q, name, &error) ? "Saved." : error->message);
	else if (g_strcmp0(path, "/query/pin") == 0)
	{
		LatticeDashboard *dashboard = lattice_app_get_dashboard(self->app);

		if (dashboard == NULL)
			return lattice_web_not_found();
		notice = g_strdup(lattice_dashboard_pin_query(dashboard, text, name, &error) != NULL
		                  ? "Pinned to the dashboard." : error->message);
	}
	else if (g_strcmp0(path, "/query/folder") == 0)
	{
		/* checked by the library: messages or attachments, bounded */
		LatticeSmartFolders *folders = lattice_app_get_smart_folders(self->app);

		if (folders == NULL)
			return lattice_web_not_found();
		notice = g_strdup(lattice_smart_folders_add(folders, name, text, &error) != NULL
		                  ? "Saved as a smart folder (in the room list)." : error->message);
	}
	else
		return lattice_web_not_found();
	return lattice_web_html(lattice_web_render_query(self, FALSE, notice));
}

/* POST /query/open (room, event): the room at a result's message. */
static HtmxResponse *
handle_query_open(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	return lattice_web_open_event(self, lattice_web_param(request, "room"), lattice_web_param(request, "event"));
}

/* ── quick search ────────────────────────────────────────────────────── */

typedef struct
{
	HtmxResponse      *deferred;   /* owned */
	LatticeWebBackend *self;       /* ref */
	gchar             *text;
} QuickJob;

static void
quick_job_free(
	QuickJob *job
){
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->text);
	g_free(job);
}

/* An empty (or messaged) #quick-results. */
static HtmxDiv *
quick_box(
	const gchar *message
){
	HtmxDiv *box = htmx_div_new();

	htmx_element_set_id(HTMX_ELEMENT(box), "quick-results");
	dress(box, "quick-results", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(box), "aria-live", "polite");
	if (message != NULL)
		adopt(box, dress(htmx_p_new(), "dim", message));
	return box;
}

static void
on_quick_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	QuickJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeQueryResult) found = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	HtmxDiv *box;

	found = lattice_query_engine_run_finish(LATTICE_QUERY_ENGINE(source), result, &error);
	if (found == NULL)
		box = quick_box(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
	else
	{
		gint room_col = lattice_query_result_find_column(found, "room");
		gint sender_col = lattice_query_result_find_column(found, "sender_name");
		gint body_col = lattice_query_result_find_column(found, "body");
		guint n = lattice_query_result_get_n_rows(found);
		HtmxUl *list = htmx_ul_new();
		guint i;

		box = quick_box(n == 0 ? "Nothing found." : NULL);
		dress(list, "quick-list", NULL);
		for (i = 0; i < MIN(n, LATTICE_WEB_MAX_QUICK_ROWS); i++)
		{
			const gchar *room_id = lattice_query_result_get_row_room_id(found, i);
			const gchar *event_id = lattice_query_result_get_row_event_id(found, i);
			HtmxLi *li = htmx_li_new();

			if (room_col >= 0)
				adopt(li, span("quick-room dim", lattice_query_result_get_cell(found, i, (guint)room_col)));
			if (sender_col >= 0)
				adopt(li, span("quick-sender", lattice_query_result_get_cell(found, i, (guint)sender_col)));
			if (body_col >= 0)
				adopt(li, span("quick-body", lattice_query_result_get_cell(found, i, (guint)body_col)));
			if (room_id != NULL && event_id != NULL)
				adopt(li, open_button(room_id, event_id));
			adopt(list, li);
		}
		adopt(box, list);
		{
			g_autofree gchar *url = lattice_web_url_with("/query", "q", job->text);

			adopt(box, lattice_web_pane_link("/", url, "quick-more", "Open in the query pane"));
		}
	}
	response = lattice_web_html(finish(box));
	lattice_web_complete(job->self, job->deferred, response);
	quick_job_free(job);
}

/*
 * handle_quick:
 *
 * GET /query/quick?q=WORDS: the first matches of quick search (the box
 * asks after a short pause in typing).  A newer search cancels the one
 * still running.
 */
static HtmxResponse *
handle_quick(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	const gchar *text;
	g_autofree gchar *lql = NULL;
	g_autofree gchar *trimmed = NULL;
	g_autoptr(GError) error = NULL;
	QuickJob *job;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	text = request_query(request);
	if (self->quick_cancel != NULL)
		g_cancellable_cancel(self->quick_cancel);
	g_clear_object(&self->quick_cancel);
	trimmed = g_strstrip(g_strdup(text != NULL ? text : ""));
	if (*trimmed == '\0')
		return lattice_web_html(finish(quick_box(NULL)));
	lql = lattice_query_quick_to_lql(trimmed, NULL, &error);
	if (lql == NULL)
		return lattice_web_html(finish(quick_box(error->message)));
	job = g_new0(QuickJob, 1);
	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->text = g_steal_pointer(&trimmed);
	self->quick_cancel = g_object_ref(htmx_response_get_cancellable(job->deferred));
	lattice_query_engine_run_async(lattice_app_get_query_engine(self->app), lql, self->quick_cancel, on_quick_done,
	                               job);
	return g_object_ref(job->deferred);
}

/*
 * lattice_web_query_register:
 *
 * The query pane and quick search routes.
 */
void
lattice_web_query_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/query", handle_query, self);
	htmx_router_get(router, "/query/quick", handle_quick, self);
	htmx_router_post(router, "/query/run", handle_query_action, self);
	htmx_router_post(router, "/query/cancel", handle_query_action, self);
	htmx_router_post(router, "/query/history", handle_query_action, self);
	htmx_router_post(router, "/query/save", handle_query_action, self);
	htmx_router_post(router, "/query/folder", handle_query_action, self);
	htmx_router_post(router, "/query/pin", handle_query_action, self);
	htmx_router_post(router, "/query/open", handle_query_open, self);
}
