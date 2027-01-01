/* lattice-web-picker.c - a plugin's media picker (/gif-search) in the web page
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeApp::plugin-media-picker keeps the picker (one at a time: a new
 * one closes the old) and pushes a "picker" event; the page then loads
 * GET /picker into the chat pane: a tab per group, a grid of previews,
 * the group's status line and "More".  Every picture is a button that
 * POSTs /picker/choose, so a click sends it (the library fetches,
 * checks and sends it to the room the command was typed in).  A plugin's
 * card (a film to ask for) is its poster, title, note and description with
 * a button per action, which POSTs /picker/act with the action's place and
 * its name: what is done is what the button said.
 *
 * The page never loads a provider's address: previews come through
 * GET /picker/preview, which asks the library
 * (lattice_media_picker_load_preview_async(): the plugin's approved
 * sites, checked bytes) and answers same-origin, inline only because the
 * sniffed bytes are an image, with no-store and nosniff like /media.  So
 * the CSP stays as it is.  Titles and group names reach the page through
 * htmx-glib's escaping only.  POSTs carry the session's CSRF token, like
 * every other.
 */

#include "lattice-web-private.h"

#include <string.h>

/* the open picker's group asked for, else its first; NULL with none */
static gchar *
group_of(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	g_auto(GStrv) groups = NULL;
	const gchar *asked = lattice_web_param(request, "group");

	if (self->picker == NULL)
		return NULL;
	groups = lattice_media_picker_dup_groups(self->picker);
	if (asked != NULL && g_strv_contains((const gchar * const *)groups, asked))
		return g_strdup(asked);
	return groups[0] != NULL ? g_strdup(groups[0]) : NULL;
}

/* the picker the request names (its id), if it is the open one */
static gboolean
picker_named(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	return self->picker != NULL && !lattice_media_picker_get_closed(self->picker) &&
	       g_strcmp0(lattice_web_param(request, "id"), lattice_media_picker_get_id(self->picker)) == 0;
}

/* /picker?id=&group=&i= as a URL (values escaped) */
static gchar *
preview_url(
	const gchar *id,
	const gchar *group,
	guint        i
){
	g_autofree gchar *eid = g_uri_escape_string(id, NULL, FALSE);
	g_autofree gchar *egroup = g_uri_escape_string(group, NULL, FALSE);

	return g_strdup_printf("/picker/preview?id=%s&group=%s&i=%u", eid, egroup, i);
}

/* a card: poster, title, note, description, a button per action */
static HtmxDiv *
render_card(
	LatticeMediaPickerItem *item,
	const gchar            *id,
	const gchar            *group,
	guint                   i
){
	const gchar * const *actions = lattice_media_picker_item_get_actions(item);
	const gchar *title = lattice_media_picker_item_get_title(item);
	gboolean busy = lattice_media_picker_item_get_busy(item);
	const gchar *note = busy ? "Asking\xe2\x80\xa6" : lattice_media_picker_item_get_note(item);
	const gchar *detail = lattice_media_picker_item_get_detail(item);
	g_autofree gchar *index = g_strdup_printf("%u", i);
	HtmxDiv *card = htmx_div_new();
	guint k;

	lattice_web_dress(card, "picker-card", NULL);
	if (lattice_media_picker_item_get_has_preview(item))
	{
		g_autofree gchar *src = preview_url(id, group, i);
		HtmxImg *img = htmx_img_new_with_src(src, "");

		htmx_img_set_loading(img, "lazy");
		lattice_web_dress(img, "picker-poster", NULL);
		lattice_web_adopt(card, img);
	}
	lattice_web_adopt(card, lattice_web_span("picker-title", title));
	if (note != NULL)
		lattice_web_adopt(card, lattice_web_span("picker-note muted", note));
	if (detail != NULL)
		lattice_web_adopt(card, lattice_web_span("picker-detail", detail));
	for (k = 0; !busy && actions != NULL && actions[k] != NULL; k++)
	{
		g_autofree gchar *place = g_strdup_printf("%u", k);
		g_autofree gchar *what = g_strdup_printf("%s: %s", title, actions[k]);
		g_autofree gchar *vals = lattice_web_vals("id", id, "group", group, "i", index, "action", place, "name",
		                                          actions[k], NULL);

		lattice_web_adopt(card, lattice_web_action_button(actions[k], "picker-action", "/picker/act", vals, "#chat", what));
	}
	return card;
}

/*
 * lattice_web_render_picker:
 *
 * The picker pane: tabs, the group's pictures, its status, More, and
 * above them @asks, a question's HTML (lattice_web_confirm_ask()) or
 * %NULL.  An empty pane ("no picker open") when there is none.
 */
gchar *
lattice_web_render_picker(
	LatticeWebBackend *self,
	const gchar       *group,
	const gchar       *asks
){
	g_auto(GStrv) groups = NULL;
	HtmxDiv *body;
	HtmxDiv *tabs;
	HtmxDiv *grid;
	GListModel *items;
	const gchar *id;
	const gchar *status;
	guint i;

	if (self->picker == NULL || lattice_media_picker_get_closed(self->picker) || group == NULL)
		return lattice_web_render_pane(self, "picker", "Pictures", NULL,
		                               lattice_web_finish(lattice_web_span("muted", "No picker is open.")));
	id = lattice_media_picker_get_id(self->picker);
	body = htmx_div_new();
	htmx_element_set_id(HTMX_ELEMENT(body), "picker");
	htmx_element_set_attribute(HTMX_ELEMENT(body), "data-picker", id);
	if (asks != NULL)
	{
		HtmxDiv *holder = htmx_div_new();

		/* our own markup, built through htmx-glib */
		htmx_node_set_html_content(HTMX_NODE(holder), asks);
		lattice_web_adopt(body, holder);
	}

	/* the tabs: one per group */
	tabs = htmx_div_new();
	lattice_web_dress(tabs, "picker-tabs", NULL);
	groups = lattice_media_picker_dup_groups(self->picker);
	for (i = 0; groups[i] != NULL; i++)
	{
		g_autofree gchar *egroup = g_uri_escape_string(groups[i], NULL, FALSE);
		g_autofree gchar *url = g_strdup_printf("/picker?group=%s", egroup);
		HtmxA *tab = lattice_web_pane_link(url, url, g_strcmp0(groups[i], group) == 0 ? "picker-tab selected"
		                                                                         : "picker-tab", groups[i]);

		lattice_web_adopt(tabs, tab);
	}
	lattice_web_adopt(body, tabs);

	/* the status line: searching, an error, nothing found */
	status = lattice_media_picker_get_group_loading(self->picker, group) ? "Searching…"
	         : lattice_media_picker_get_group_status(self->picker, group);
	if (status != NULL)
		lattice_web_adopt(body, lattice_web_span("picker-status muted", status));

	/* the pictures: each a button that sends it */
	grid = htmx_div_new();
	lattice_web_dress(grid, "picker-grid", NULL);
	items = lattice_media_picker_get_items(self->picker, group);
	for (i = 0; items != NULL && i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeMediaPickerItem) item = g_list_model_get_item(items, i);
		const gchar *title = lattice_media_picker_item_get_title(item);
		g_autofree gchar *src = preview_url(id, group, i);
		g_autofree gchar *index = g_strdup_printf("%u", i);
		g_autofree gchar *vals = lattice_web_vals("id", id, "group", group, "i", index, NULL);
		HtmxButton *button;
		HtmxImg *img;

		if (lattice_media_picker_item_get_is_card(item))
		{
			lattice_web_adopt(grid, render_card(item, id, group, i));
			continue;
		}
		button = lattice_web_action_button("", "picker-item", "/picker/choose", vals, "#chat",
		                                   (title != NULL && *title != '\0') ? title : "GIF");
		img = htmx_img_new_with_src(src, (title != NULL && *title != '\0') ? title : "GIF");
		htmx_img_set_loading(img, "lazy");
		lattice_web_dress(img, "picker-image", NULL);
		lattice_web_adopt(button, img);
		lattice_web_adopt(grid, button);
	}
	lattice_web_adopt(body, grid);
	if (lattice_media_picker_get_group_has_more(self->picker, group))
	{
		g_autofree gchar *vals = lattice_web_vals("id", id, "group", group, NULL);

		lattice_web_adopt(body, lattice_web_action_button("More", "picker-more", "/picker/more", vals, "#chat", NULL));
	}
	lattice_web_adopt(body, lattice_web_action_button("Close", "picker-close", "/picker/close",
	                                                  "{}", "#chat", NULL));
	return lattice_web_render_pane(self, "picker", lattice_media_picker_get_title(self->picker),
	                               lattice_media_picker_get_room_id(self->picker), lattice_web_finish(body));
}

static HtmxResponse *
pane(
	gchar *html
){
	HtmxResponse *response = lattice_web_html(html);

	return response;
}

/* GET /picker[?group=]: the pane */
static HtmxResponse *
handle_picker(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autofree gchar *group = NULL;
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	group = group_of(self, request);
	return pane(lattice_web_render_picker(self, group, NULL));
}

typedef struct
{
	HtmxResponse *deferred;   /* ref */
} PreviewJob;

static void
on_preview(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PreviewJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	g_autofree gchar *mime = NULL;

	bytes = lattice_media_picker_load_preview_finish(LATTICE_MEDIA_PICKER(source), result, &mime, &error);
	if (bytes == NULL || mime == NULL || !g_str_has_prefix(mime, "image/"))
	{
		response = htmx_response_new_with_content("preview unavailable");
		htmx_response_set_status(response, 502);
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
	}
	else
	{
		/* checked image bytes only (the library sniffed them): inline */
		response = htmx_response_new();
		htmx_response_set_bytes(response, bytes);
		htmx_response_set_status(response, 200);
		htmx_response_set_content_type(response, mime);
		htmx_response_add_header(response, "Content-Disposition", "inline");
	}
	htmx_response_complete(job->deferred, response);
	g_object_unref(job->deferred);
	g_free(job);
}

/* GET /picker/preview?id=&group=&i=: a preview, through the library */
static HtmxResponse *
handle_preview(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeMediaPickerItem *item;
	HtmxResponse *gate;
	PreviewJob *job;
	const gchar *index;
	guint64 i = 0;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	index = lattice_web_param(request, "i");
	if (!picker_named(self, request) || index == NULL || !g_ascii_string_to_unsigned(index, 10, 0, 1000, &i, NULL))
		return lattice_web_not_found();
	item = lattice_media_picker_lookup(self->picker, lattice_web_param(request, "group"), (guint)i);
	if (item == NULL)
		return lattice_web_not_found();
	job = g_new0(PreviewJob, 1);
	job->deferred = htmx_response_new_deferred();
	lattice_media_picker_load_preview_async(self->picker, item, htmx_response_get_cancellable(job->deferred), on_preview,
	                                        job);
	return g_object_ref(job->deferred);
}

typedef struct
{
	LatticeWebBackend      *self;      /* ref */
	HtmxResponse           *deferred;  /* ref, or NULL while it waits for "Send anyway" */
	gchar                  *room_id;
	gchar                  *group;     /* the tab it was picked in */
	gchar                  *sid;       /* the browser session that picked it */
	LatticeMediaPicker     *picker;    /* ref */
	LatticeMediaPickerItem *item;      /* ref */
} ChooseJob;

static void
choose_job_free(
	ChooseJob *job
){
	g_object_unref(job->self);
	g_clear_object(&job->deferred);
	g_free(job->room_id);
	g_free(job->group);
	g_free(job->sid);
	g_object_unref(job->picker);
	g_object_unref(job->item);
	g_free(job);
}

static HtmxResponse *choose(LatticeWebBackend *self, HtmxRequest *request, const gchar *room_id, const gchar *thread,
                            const gchar *sid, gboolean agreed, gpointer data);

static void
on_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ChooseJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	g_autoptr(HtmxResponse) deferred = g_steal_pointer(&job->deferred);
	g_autoptr(LatticeWebBackend) self = g_object_ref(job->self);

	if (lattice_media_picker_choose_finish(LATTICE_MEDIA_PICKER(source), result, &error))
	{
		/* sent: back to the room, the picture on its way */
		response = lattice_web_html(lattice_web_render_chat(self, job->room_id, NULL, NULL, NULL));
		choose_job_free(job);
	}
	else if (self->app == NULL || lattice_web_needs_gate(self))
	{
		response = lattice_web_html(NULL);
		choose_job_free(job);
	}
	else
	{
		g_autofree gchar *group = g_strdup(job->group);
		g_autofree gchar *room_id = g_strdup(job->room_id);
		g_autofree gchar *asks = NULL;

		/* somebody's session is not verified: the question keeps the job */
		asks = lattice_web_confirm_ask(self, job->sid, room_id, NULL, "page", error, choose, job,
		                               (GDestroyNotify)choose_job_free);
		if (asks == NULL)
		{
			g_autofree gchar *notice = g_strdup_printf("Could not send it: %s", error->message);

			lattice_web_set_status(self, notice);
		}
		/* the pictures stay, with the tab they were in */
		response = lattice_web_html(lattice_web_render_picker(self, group, asks));
	}
	lattice_web_complete(self, deferred, response);
}

/* Sends the picture of the job @data, for POST /picker/choose and for its
 * "Send anyway" (LatticeWebSendAgain); the caller keeps @data. */
static HtmxResponse *
choose(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	const ChooseJob *asked = data;
	ChooseJob *job;

	(void)request;
	(void)thread;
	/* closed meanwhile: there is nothing to send it with */
	if (asked->picker != self->picker || lattice_media_picker_get_closed(asked->picker))
		return lattice_web_html(lattice_web_render_chat(self, room_id, NULL, NULL,
		                                                "Nothing was sent: the picker was closed."));
	if (agreed)
		lattice_web_confirm_agree(self, room_id, NULL);
	job = g_new0(ChooseJob, 1);
	job->self = g_object_ref(self);
	job->deferred = htmx_response_new_deferred();
	job->room_id = g_strdup(room_id);
	job->group = g_strdup(asked->group);
	job->sid = g_strdup(sid);
	job->picker = g_object_ref(asked->picker);
	job->item = g_object_ref(asked->item);
	lattice_media_picker_choose_async(job->picker, job->item, NULL, on_chosen, job);
	return g_object_ref(job->deferred);
}

/* POST /picker/choose (id, group, i): send that picture */
static HtmxResponse *
handle_choose(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeMediaPickerItem *item;
	HtmxResponse *gate;
	ChooseJob asked = { NULL, NULL, NULL, NULL, NULL, NULL, NULL };
	g_autofree gchar *sid = NULL;
	const gchar *index;
	guint64 i = 0;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	index = lattice_web_param(request, "i");
	if (!picker_named(self, request) || index == NULL || !g_ascii_string_to_unsigned(index, 10, 0, 1000, &i, NULL))
		return lattice_web_not_found();
	item = lattice_media_picker_lookup(self->picker, lattice_web_param(request, "group"), (guint)i);
	if (item == NULL)
		return lattice_web_not_found();
	sid = lattice_web_request_sid(self, request);
	asked.group = (gchar *)lattice_web_param(request, "group");
	asked.picker = self->picker;
	asked.item = item;
	return choose(self, request, lattice_media_picker_get_room_id(self->picker), NULL, sid, FALSE, &asked);
}

/* POST /picker/act (id, group, i, action, name): a card's action, when it
 * is still the one the button said */
static HtmxResponse *
handle_act(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *group = NULL;
	LatticeMediaPickerItem *item;
	const gchar * const *actions;
	const gchar *index;
	const gchar *place;
	HtmxResponse *gate;
	guint64 i = 0;
	guint64 k = 0;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	index = lattice_web_param(request, "i");
	place = lattice_web_param(request, "action");
	if (!picker_named(self, request) || index == NULL || place == NULL ||
	    !g_ascii_string_to_unsigned(index, 10, 0, 1000, &i, NULL) ||
	    !g_ascii_string_to_unsigned(place, 10, 0, LATTICE_MEDIA_PICKER_MAX_ACTIONS, &k, NULL))
		return lattice_web_not_found();
	item = lattice_media_picker_lookup(self->picker, lattice_web_param(request, "group"), (guint)i);
	if (item == NULL || !lattice_media_picker_item_get_is_card(item))
		return lattice_web_not_found();
	group = group_of(self, request);
	actions = lattice_media_picker_item_get_actions(item);
	if (actions == NULL || k >= g_strv_length((gchar **)actions) ||
	    g_strcmp0(actions[k], lattice_web_param(request, "name")) != 0)
		lattice_web_set_status(self, "That is no longer possible.");
	else if (!lattice_media_picker_act(self->picker, item, (guint)k, &error))
		lattice_web_set_status(self, error->message);
	return pane(lattice_web_render_picker(self, group, NULL));
}

/* POST /picker/more (id, group): the plugin's next page */
static HtmxResponse *
handle_more(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *group = NULL;
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (!picker_named(self, request))
		return lattice_web_not_found();
	group = group_of(self, request);
	if (group != NULL && !lattice_media_picker_load_more(self->picker, group, &error))
		lattice_web_set_status(self, error->message);
	return pane(lattice_web_render_picker(self, group, NULL));
}

/* POST /picker/close: closes it; back to its room */
static HtmxResponse *
handle_close(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autofree gchar *room = NULL;
	HtmxResponse *gate;

	(void)request;
	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (self->picker != NULL)
	{
		room = g_strdup(lattice_media_picker_get_room_id(self->picker));
		lattice_media_picker_close(self->picker);
	}
	return lattice_web_html(lattice_web_render_chat(self, room, NULL, NULL, NULL));
}

/* ── following the picker ────────────────────────────────────────────── */

static void
forget_picker(
	LatticeWebBackend *self
){
	if (self->picker == NULL)
		return;
	g_signal_handlers_disconnect_by_data(self->picker, self);
	g_clear_object(&self->picker);
}

static void
on_group_changed(
	LatticeMediaPicker *picker,
	const gchar        *group,
	gpointer            user_data
){
	LatticeWebBackend *self = user_data;

	(void)picker;
	(void)group;
	self->picker_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

static void
on_closed(
	LatticeMediaPicker *picker,
	gpointer            user_data
){
	LatticeWebBackend *self = user_data;

	(void)picker;
	forget_picker(self);
}

/*
 * lattice_web_picker_show:
 *
 * LatticeApp::plugin-media-picker: keep it (an older one closes) and
 * tell the page, which loads /picker.
 */
void
lattice_web_picker_show(
	LatticeWebBackend  *self,
	LatticeMediaPicker *picker
){
	if (self->picker != NULL)
	{
		LatticeMediaPicker *old = g_object_ref(self->picker);

		forget_picker(self);
		lattice_media_picker_close(old);
		g_object_unref(old);
	}
	self->picker = g_object_ref(picker);
	g_signal_connect(picker, "group-changed", G_CALLBACK(on_group_changed), self);
	g_signal_connect(picker, "closed", G_CALLBACK(on_closed), self);
	self->picker_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* the picker goes with the run */
void
lattice_web_picker_stop(
	LatticeWebBackend *self
){
	if (self->picker != NULL)
	{
		LatticeMediaPicker *old = g_object_ref(self->picker);

		forget_picker(self);
		lattice_media_picker_close(old);
		g_object_unref(old);
	}
}

/*
 * lattice_web_picker_register:
 *
 * The picker's routes.
 */
void
lattice_web_picker_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/picker", handle_picker, self);
	htmx_router_get(router, "/picker/preview", handle_preview, self);
	htmx_router_post(router, "/picker/choose", handle_choose, self);
	htmx_router_post(router, "/picker/act", handle_act, self);
	htmx_router_post(router, "/picker/more", handle_more, self);
	htmx_router_post(router, "/picker/close", handle_close, self);
}
