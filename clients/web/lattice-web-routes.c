/* lattice-web-routes.c - what the web frontend's requests do
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The routes behind the guard in lattice-web-backend.c.  Each one
 * validates its inputs (ids are bounded, UTF-8, free of control
 * characters, and must name a room the active account holds), hands the
 * action to liblattice (LatticeChatController for send, reply, react,
 * edit and cancel; LatticeAccountManager and LatticeAccount for sign-in;
 * LatticeAppLock for unlocking) and answers with freshly rendered HTML.
 *
 * Plain form posts (sign-in, passphrase, unlock) answer 303 to the page
 * (post, redirect, get), so a reload never posts a password twice.  A
 * password or passphrase is copied out of the request once, handed to
 * the library and wiped (htmx-glib wipes the request's own copies).
 *
 * This file also holds what liblattice asks a frontend for: the
 * LatticeSecretPrompt (the passphrase gate) and the LatticeNotifier (a
 * status line; the body only when notifications.show_content allows it,
 * which the library decides before calling).
 */

#include "lattice-web-private.h"

#include <string.h>

/* The longest reaction key accepted (an emoji or a short text). */
#define MAX_REACTION_KEY (64)

/*
 * lattice_web_valid_id:
 *
 * @value if it can be a room or event id: present, at most
 * LATTICE_WEB_MAX_ID bytes, UTF-8, no control characters.  Whether it
 * names anything is the library's question.
 */
const gchar *
lattice_web_valid_id(
	const gchar *value
){
	const gchar *p;

	if (value == NULL || *value == '\0' || strlen(value) > LATTICE_WEB_MAX_ID || !g_utf8_validate(value, -1, NULL))
		return NULL;
	for (p = value; *p != '\0'; p++)
	{
		if ((guchar)*p < 0x20 || *p == 0x7f)
			return NULL;
	}
	return value;
}

/* A request field from the form body, else the query. */
static const gchar *
param(
	HtmxRequest *request,
	const gchar *name
){
	const gchar *value;

	value = htmx_request_get_form_value(request, name);
	if (value == NULL)
		value = htmx_request_get_query_param(request, name);
	return value;
}

/* The room a request names, if the active account has it. */
static const gchar *
request_room(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	const gchar *room_id;

	room_id = lattice_web_valid_id(param(request, "room"));
	if (room_id == NULL || self->rooms == NULL || lattice_room_list_model_lookup(self->rooms, room_id) == NULL)
		return NULL;
	return room_id;
}

/*
 * request_thread:
 *
 * The thread a request names (the "thread" field, sent by a thread
 * pane's composer and its buttons), if the library has that thread in
 * @room_id; else %NULL, and the action goes to the room.
 */
static const gchar *
request_thread(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id
){
	const gchar *root;

	root = lattice_web_valid_id(param(request, "thread"));
	if (root == NULL || room_id == NULL || lattice_app_get_thread_timeline(self->app, room_id, root) == NULL)
		return NULL;
	return root;
}

/* The controller for @room_id, or for its thread @root. */
static LatticeChatController *
controller_for(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *root
){
	if (room_id == NULL)
		return NULL;
	return (root != NULL) ? lattice_app_get_thread_controller(self->app, room_id, root)
	                      : lattice_app_get_chat_controller(self->app, room_id);
}

static HtmxResponse *
not_found(void)
{
	HtmxResponse *response;

	response = htmx_response_new_with_content("no such room");
	htmx_response_set_status(response, 404);
	htmx_response_set_content_type(response, "text/plain; charset=utf-8");
	return response;
}

/*
 * gated:
 *
 * Fragments are not served behind the gate (locked, asking for the
 * passphrase, signed out): the page reloads and shows the gate instead.
 */
static HtmxResponse *
gated(
	LatticeWebBackend *self
){
	HtmxResponse *response;

	if (!lattice_web_needs_gate(self))
		return NULL;
	response = htmx_response_new_with_content("");
	htmx_response_set_status(response, 200);
	htmx_response_refresh(response);
	return response;
}

/* Answers a plain form post with 303 to the page. */
static HtmxResponse *
see_page(void)
{
	HtmxResponse *response;

	response = htmx_response_new_with_content("");
	htmx_response_set_status(response, 303);
	htmx_response_add_header(response, "Location", "/");
	return response;
}

/* ── the helpers, for the other route files ──────────────────────────── */

/* lattice_web_param: a request field from the form body, else the query. */
const gchar *
lattice_web_param(
	HtmxRequest *request,
	const gchar *name
){
	return param(request, name);
}

/* lattice_web_request_room: the "room" a request names, if the account holds it. */
const gchar *
lattice_web_request_room(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	return request_room(self, request);
}

/* lattice_web_request_thread: the "thread" of a request, if the library knows it. */
const gchar *
lattice_web_request_thread(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id
){
	return request_thread(self, request, room_id);
}

/* lattice_web_controller_for: the controller of @room_id or its thread @root. */
LatticeChatController *
lattice_web_controller_for(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *root
){
	return controller_for(self, room_id, root);
}

/* lattice_web_not_found: the plain 404 every refused id gets. */
HtmxResponse *
lattice_web_not_found(void)
{
	return not_found();
}

/* lattice_web_see_page: back to the page, after a gate's form. */
HtmxResponse *
lattice_web_see_page(void)
{
	return see_page();
}

/* lattice_web_gated: the refresh a fragment gets behind the gate, else NULL. */
HtmxResponse *
lattice_web_gated(
	LatticeWebBackend *self
){
	return gated(self);
}

/*
 * lattice_web_complete:
 *
 * Completes @deferred with @response, unless the gate closed while the
 * answer was on its way: then the page gets the gate's refresh, and
 * nothing of a room.
 */
void
lattice_web_complete(
	LatticeWebBackend *self,
	HtmxResponse      *deferred,
	HtmxResponse      *response
){
	g_autoptr(HtmxResponse) gate = (self->app != NULL) ? gated(self) : NULL;

	htmx_response_complete(deferred, gate != NULL ? gate : response);
}

/*
 * app_locked:
 *
 * The app lock is closed: whoever holds the page must open it first.
 * The other gates' forms (a passphrase, a sign-in) are not served then,
 * and what they post is not taken either.
 */
static gboolean
app_locked(
	LatticeWebBackend *self
){
	LatticeAppLock *lock = lattice_app_get_app_lock(self->app);

	return lock != NULL && lattice_app_lock_get_locked(lock);
}

/*
 * lattice_web_lookup_item:
 *
 * The timeline item @event_id of @room_id: in the room's timeline, or in
 * one of its threads' (a reply in a thread lives there).  The item
 * belongs to the library; %NULL when it is not loaded.
 */
LatticeTimelineItem *
lattice_web_lookup_item(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
){
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;
	GListModel *threads;
	guint i;

	if (room_id == NULL || event_id == NULL)
		return NULL;
	timeline = lattice_app_get_timeline(self->app, room_id);
	item = (timeline != NULL) ? lattice_timeline_model_lookup(timeline, event_id, NULL) : NULL;
	threads = (item == NULL) ? lattice_app_get_threads(self->app, room_id) : NULL;
	for (i = 0; item == NULL && threads != NULL && i < g_list_model_get_n_items(threads); i++)
	{
		g_autoptr(LatticeThread) t = g_list_model_get_item(threads, i);
		LatticeTimelineModel *tl = lattice_app_get_thread_timeline(self->app, room_id, lattice_thread_get_root_id(t));

		item = (tl != NULL) ? lattice_timeline_model_lookup(tl, event_id, NULL) : NULL;
	}
	return item;
}

/* ── the chat ────────────────────────────────────────────────────────── */

/* GET /rooms: the room list (it refreshes itself on "rooms"). */
static HtmxResponse *
handle_rooms(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	return lattice_web_html(lattice_web_render_rooms(self, request_room(self, request), FALSE));
}

/*
 * handle_group_toggle:
 *
 * POST /groups/toggle (key: a group, room: the open room): collapses or
 * expands the group (lattice_app_set_room_group_collapsed(), stored with
 * the account) and answers with the room list.
 */
static HtmxResponse *
handle_group_toggle(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *group;
	LatticeRoomListModel *rooms;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	group = param(request, "key");
	rooms = lattice_app_get_rooms(self->app);
	if (group == NULL || rooms == NULL || !lattice_room_group_id_is_valid(group))
		return not_found();
	lattice_app_set_room_group_collapsed(self->app, group, !lattice_room_list_model_get_group_collapsed(rooms, group),
	                                     NULL);
	return lattice_web_html(lattice_web_render_rooms(self, request_room(self, request), FALSE));
}

/* GET /chat: one room's pane, and the room list's selection with it. */
static HtmxResponse *
handle_chat(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	g_autofree gchar *chat = NULL;
	g_autofree gchar *rooms = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	/* the read marker and the plugins' room_opened hook */
	lattice_app_open_room(self->app, room_id);
	lattice_web_widgets_hide(self);
	chat = lattice_web_render_chat(self, room_id, NULL, NULL, NULL);
	rooms = lattice_web_render_rooms(self, room_id, TRUE);
	return lattice_web_html(g_strconcat(chat, rooms, NULL));
}

/*
 * GET /timeline: one room's rows (they refresh on "timeline"), or the
 * ones around a message (at).  Nothing is read by this: a page in a
 * background tab refreshes too.  The page says what was seen (POST /read).
 */
static HtmxResponse *
handle_timeline(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	thread = request_thread(self, request, room_id);
	return lattice_web_html(lattice_web_render_timeline(self, room_id, thread,
	                                                    lattice_web_valid_id(htmx_request_get_query_param(request, "at"))));
}

/*
 * handle_read:
 *
 * POST /read (room, thread): the newest messages are on a visible page:
 * the read marker (and receipt) moves.  The script sends it; it is not
 * activity for the app lock (guard_middleware()).
 */
static HtmxResponse *
handle_read(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	thread = request_thread(self, request, room_id);
	if (thread != NULL)
		lattice_app_mark_thread_read(self->app, room_id, thread);
	else
		lattice_app_mark_read(self->app, room_id);
	return lattice_web_html(NULL);
}

/*
 * handle_thread:
 *
 * GET /thread?room=ID&root=ID: the thread in the chat pane's place (its
 * root and replies, a composer that replies in it).  The root must be a
 * thread the library knows in that room.
 */
static HtmxResponse *
handle_thread(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *root;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	if (htmx_request_get_query_param(request, "part") == NULL)
		lattice_web_widgets_hide(self);
	room_id = request_room(self, request);
	root = lattice_web_valid_id(htmx_request_get_query_param(request, "root"));
	if (room_id == NULL || root == NULL || lattice_app_get_thread_timeline(self->app, room_id, root) == NULL)
		return not_found();
	lattice_app_mark_thread_read(self->app, room_id, root);
	return lattice_web_html(lattice_web_render_chat(self, room_id, root, NULL, NULL));
}

/* GET /threads?room=ID: the room's threads in the chat pane's place. */
static HtmxResponse *
handle_threads(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	if (htmx_request_get_query_param(request, "part") == NULL)
		lattice_web_widgets_hide(self);
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	return lattice_web_html(lattice_web_render_threads(self, room_id));
}

/* ── room settings ───────────────────────────────────────────────────── */

/* GET /room-settings?room=ID[&part=1]: the room's settings. */
static HtmxResponse *
handle_room_settings(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	gboolean part;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	if (htmx_request_get_query_param(request, "part") == NULL)
		lattice_web_widgets_hide(self);
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	part = g_strcmp0(htmx_request_get_query_param(request, "part"), "1") == 0;
	return lattice_web_html(lattice_web_render_room_settings(self, room_id, !part, NULL));
}

/* One room settings change waiting for the library. */
typedef struct
{
	HtmxResponse      *deferred;   /* the placeholder the server holds (owned) */
	LatticeWebBackend *self;       /* ref */
	gchar             *room_id;
	const gchar       *done;       /* what to say when it worked (static) */
	gboolean           leave;      /* the answer is a redirect to the page */
} RoomJob;

static void
room_job_free(
	RoomJob *job
){
	g_clear_object(&job->deferred);
	g_clear_object(&job->self);
	g_free(job->room_id);
	g_free(job);
}

static RoomJob *
room_job_new(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *done
){
	RoomJob *job = g_new0(RoomJob, 1);

	job->deferred = htmx_response_new_deferred();
	job->self = g_object_ref(self);
	job->room_id = g_strdup(room_id);
	job->done = done;
	return job;
}

/* The change finished (or failed): the settings again, with a notice. */
static void
room_job_complete(
	RoomJob      *job,
	const GError *error
){
	g_autoptr(HtmxResponse) response = NULL;

	if (job->leave && error == NULL)
	{
		/* the room is gone from the list: back to the page */
		response = htmx_response_new_with_content("");
		htmx_response_redirect(response, "/");
	}
	else
		response = lattice_web_html(lattice_web_render_room_settings(job->self, job->room_id, FALSE,
		                                                             error != NULL ? error->message : job->done));
	lattice_web_complete(job->self, job->deferred, response);
	room_job_free(job);
}

static void
on_room_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)lattice_room_action_finish(LATTICE_ROOM(source), result, &error);
	room_job_complete(user_data, error);
}

static void
on_room_level_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	(void)lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error);
	room_job_complete(user_data, error);
}

/* An enum value from its nick, as the settings forms post it. */
static gboolean
enum_from_nick(
	GType        type,
	const gchar *nick,
	gint        *value
){
	GEnumClass *klass;
	GEnumValue *v;

	if (nick == NULL)
		return FALSE;
	klass = g_type_class_ref(type);
	v = g_enum_get_value_by_nick(klass, nick);
	if (v != NULL)
		*value = v->value;
	g_type_class_unref(klass);
	return v != NULL;
}

/*
 * handle_room_change:
 *
 * POST /room/name, /room/topic, /room/notify, /room/join-rule,
 * /room/history, /room/encrypt, /room/leave (room, value): one change,
 * made by the library (which checks the account's power level again,
 * and the values); the answer waits for it (deferred) and shows the
 * settings with what happened.  Values are bounded and UTF-8; enum
 * values must be one the form offers.
 */
static HtmxResponse *
handle_room_change(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *path;
	const gchar *value;
	LatticeRoom *room;
	RoomJob *job;
	gint e;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	room = (room_id != NULL) ? lattice_app_get_room(self->app, room_id) : NULL;
	if (room == NULL)
		return not_found();
	path = htmx_request_get_path(request);
	value = param(request, "value");
	if (value != NULL && (strlen(value) > 4096 || !g_utf8_validate(value, -1, NULL)))
		return not_found();

	if (g_strcmp0(path, "/room/name") == 0 && value != NULL)
	{
		job = room_job_new(self, room_id, "Name saved.");
		lattice_room_set_name_async(room, value, NULL, on_room_action_done, job);
	}
	else if (g_strcmp0(path, "/room/topic") == 0 && value != NULL)
	{
		job = room_job_new(self, room_id, "Topic saved.");
		lattice_room_set_topic_async(room, value, NULL, on_room_action_done, job);
	}
	else if (g_strcmp0(path, "/room/notify") == 0 &&
	         enum_from_nick(LATTICE_TYPE_ROOM_NOTIFICATION_LEVEL, value, &e) &&
	         lattice_app_get_notification_settings(self->app) != NULL)
	{
		job = room_job_new(self, room_id, "Notifications saved.");
		lattice_notification_settings_set_room_level_async(lattice_app_get_notification_settings(self->app), room_id,
		                                                   (LatticeRoomNotificationLevel)e, NULL, on_room_level_done,
		                                                   job);
	}
	else if (g_strcmp0(path, "/room/join-rule") == 0 && enum_from_nick(LATTICE_TYPE_JOIN_RULE, value, &e) &&
	         (e == LATTICE_JOIN_RULE_PUBLIC || e == LATTICE_JOIN_RULE_INVITE || e == LATTICE_JOIN_RULE_KNOCK))
	{
		job = room_job_new(self, room_id, "Who can join: saved.");
		lattice_room_set_join_rule_async(room, (LatticeJoinRule)e, NULL, on_room_action_done, job);
	}
	else if (g_strcmp0(path, "/room/history") == 0 && enum_from_nick(LATTICE_TYPE_HISTORY_VISIBILITY, value, &e))
	{
		job = room_job_new(self, room_id, "Who can read history: saved.");
		lattice_room_set_history_visibility_async(room, (LatticeHistoryVisibility)e, NULL, on_room_action_done, job);
	}
	else if (g_strcmp0(path, "/room/encrypt") == 0)
	{
		job = room_job_new(self, room_id, "Encryption is on.");
		lattice_room_enable_encryption_async(room, NULL, on_room_action_done, job);
	}
	else if (g_strcmp0(path, "/room/leave") == 0)
	{
		job = room_job_new(self, room_id, "Left the room.");
		job->leave = TRUE;
		lattice_room_leave_async(room, NULL, on_room_action_done, job);
	}
	else
		return not_found();
	return g_object_ref(job->deferred);
}

/* ── composer completion ─────────────────────────────────────────────── */

/*
 * request_cursor:
 *
 * The composer's cursor in characters (the script sends it; it counts
 * code points, not UTF-16 units), clamped to @text.  Without one, the
 * end of the text.
 */
static gint
request_cursor(
	HtmxRequest *request,
	const gchar *text
){
	const gchar *value;
	glong length;
	gint64 at;

	length = (text != NULL) ? g_utf8_strlen(text, -1) : 0;
	value = param(request, "cursor");
	if (value == NULL || !g_ascii_string_to_signed(value, 10, 0, G_MAXINT, &at, NULL))
		return (gint)length;
	return (gint)MIN(at, (gint64)length);
}

/* The composer text of a request, if it is valid UTF-8 of a sane size. */
static const gchar *
request_body(
	HtmxRequest *request
){
	const gchar *body;

	body = param(request, "body");
	if (body == NULL || strlen(body) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(body, -1, NULL))
		return NULL;
	return body;
}

/*
 * handle_complete:
 *
 * GET /complete?room=ID[&thread=ID]&body=TEXT&cursor=N: the suggestion
 * list for the trigger at the cursor (the library decides what that is).
 */
static HtmxResponse *
handle_complete(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;
	const gchar *body;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	if (room_id == NULL)
		return not_found();
	thread = request_thread(self, request, room_id);
	body = request_body(request);
	return lattice_web_html(lattice_web_render_completion(self, room_id, thread, body,
	                                                      request_cursor(request, body)));
}

/*
 * handle_complete_apply:
 *
 * POST /complete/apply (room, thread, body, cursor, key = the position in
 * the list): recomputes the list for that text and cursor, applies that
 * candidate (lattice_composer_completion_apply()) and answers with the
 * composer holding the result, its cursor after the insertion.  Nothing
 * is trusted from the browser but the position: the text inserted is the
 * library's.
 */
static HtmxResponse *
handle_complete_apply(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;
	const gchar *body;
	const gchar *key;
	g_autoptr(GListModel) items = NULL;
	g_autoptr(LatticeCompletionItem) item = NULL;
	g_autofree gchar *result = NULL;
	guint64 index;
	gint cursor;
	gint new_cursor = -1;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	body = request_body(request);
	key = param(request, "key");
	if (room_id == NULL || body == NULL || key == NULL ||
	    !g_ascii_string_to_unsigned(key, 10, 0, LATTICE_WEB_MAX_COMPLETIONS - 1, &index, NULL))
		return not_found();
	thread = request_thread(self, request, room_id);
	cursor = request_cursor(request, body);
	items = lattice_web_completion_items(self, room_id, thread, body, cursor);
	if (items == NULL || (guint)index >= g_list_model_get_n_items(items))
		return lattice_web_html(lattice_web_render_composer(self, room_id, thread, body, NULL));
	item = g_list_model_get_item(items, (guint)index);
	result = lattice_composer_completion_apply(body, cursor, item, &new_cursor);
	return lattice_web_html(lattice_web_render_composer_at(self, room_id, thread, result != NULL ? result : body,
	                                                       NULL, NULL, result != NULL ? new_cursor : -1));
}

/* ── Security & Privacy ──────────────────────────────────────────────── */

/* GET /security: the pane (part=1: the refreshable part only). */
static HtmxResponse *
handle_security(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	gboolean part;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	if (htmx_request_get_query_param(request, "part") == NULL)
		lattice_web_widgets_hide(self);
	part = g_strcmp0(htmx_request_get_query_param(request, "part"), "1") == 0;
	/* somebody looks at the request: its popup goes from every page */
	if (self->verify_seen != self->verify_n)
	{
		self->verify_seen = self->verify_n;
		self->security_dirty = TRUE;
		lattice_web_queue_push(self, NULL);
	}
	return lattice_web_html(lattice_web_render_security(self, !part));
}

/* GET /verify/ask: the popup of a waiting request, or its empty place. */
static HtmxResponse *
handle_verify_ask(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;

	(void)request;
	(void)params;
	if ((gate = gated(self)) != NULL)
		return gate;
	return lattice_web_html(lattice_web_render_verify_ask(self));
}

/* POST /verify/later (n): "Not now" to the request the popup was drawn for;
 * the request still waits, and the sidebar still says so. */
static HtmxResponse *
handle_verify_later(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	const gchar *which;
	HtmxResponse *gate;
	guint64 n = 0;

	(void)params;
	if ((gate = gated(self)) != NULL)
		return gate;
	which = param(request, "n");
	if (which != NULL && g_ascii_string_to_unsigned(which, 10, 0, G_MAXUINT, &n, NULL) && (guint)n == self->verify_n)
		self->verify_seen = self->verify_n;
	return lattice_web_html(lattice_web_render_verify_ask(self));
}

/* The security part with @error (if any) as its notice. */
static HtmxResponse *
security_part(
	LatticeWebBackend *self,
	const GError      *error
){
	if (error != NULL)
		lattice_web_set_status(self, error->message);
	return lattice_web_html(lattice_web_render_security(self, FALSE));
}

/*
 * handle_verify:
 *
 * POST /verify (device=ID): verify another of our own sessions.  Other
 * people are verified from their request (or from the desktop and
 * terminal apps); the web frontend starts flows with our sessions only.
 */
static HtmxResponse *
handle_verify(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeSecurityCenter *security;
	const gchar *device_id;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVerificationSession) session = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	security = lattice_app_get_security(self->app);
	device_id = lattice_web_valid_id(param(request, "device"));
	if (security == NULL || device_id == NULL)
		return not_found();
	session = lattice_security_center_verify_device(security, lattice_security_center_get_user_id(security),
	                                                device_id, &error);
	if (session != NULL)
		lattice_web_set_verification(self, session);
	return security_part(self, error);
}

/*
 * handle_verification:
 *
 * POST /verification (action=accept|sas|match|mismatch|cancel|close):
 * one step of the verification the pane shows; "n" names the one the
 * button was drawn for, so "They match" never reaches another that took
 * its place.  A step the state does not allow is the library's error,
 * shown as the notice.
 */
static HtmxResponse *
handle_verification(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeVerificationSession *v;
	const gchar *action;
	const gchar *which;
	guint64 n = 0;
	g_autoptr(GError) error = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	v = self->verify;
	action = param(request, "action");
	which = param(request, "n");
	if (v == NULL || action == NULL)
		return not_found();
	if (which == NULL || !g_ascii_string_to_unsigned(which, 10, 0, G_MAXUINT, &n, NULL) || (guint)n != self->verify_n)
	{
		lattice_web_set_status(self, "That was another verification: nothing was done. Look at this one first.");
		return security_part(self, NULL);
	}
	if (g_strcmp0(action, "accept") == 0)
		(void)lattice_verification_session_accept(v, &error);
	else if (g_strcmp0(action, "sas") == 0)
		(void)lattice_verification_session_start_sas(v, &error);
	else if (g_strcmp0(action, "match") == 0)
		(void)lattice_verification_session_confirm(v, &error);
	else if (g_strcmp0(action, "mismatch") == 0)
		lattice_verification_session_mismatch(v);
	else if (g_strcmp0(action, "cancel") == 0)
		lattice_verification_session_cancel(v);
	else if (g_strcmp0(action, "close") == 0)
	{
		if (!lattice_verification_session_is_finished(v))
			lattice_verification_session_cancel(v);
		lattice_web_next_verification(self);
	}
	else
		return not_found();
	return security_part(self, error);
}

/* ── media ───────────────────────────────────────────────────────────── */

/* One /media request waiting for the library's download. */
typedef struct
{
	HtmxResponse *deferred;   /* the placeholder the server holds (owned) */
	gchar        *filename;   /* the event's body: a name hint, untrusted */
} MediaJob;

static void
media_job_free(
	MediaJob *job
){
	g_clear_object(&job->deferred);
	g_free(job->filename);
	g_free(job);
}

/*
 * lattice_web_attachment_disposition:
 *
 * "attachment; filename=...; filename*=UTF-8''..." for @name: the plain
 * form keeps only [A-Za-z0-9._-] (anything else becomes "_"), the
 * RFC 5987 form is percent-encoded, so no quote, CR or LF from a
 * sender's file name ever reaches a header.
 */
gchar *
lattice_web_attachment_disposition(
	const gchar *name
){
	g_autofree gchar *plain = NULL;
	g_autofree gchar *encoded = NULL;
	gchar *p;

	if (name == NULL || *name == '\0' || !g_utf8_validate(name, -1, NULL))
		name = "download";
	plain = g_strndup(name, 200);
	for (p = plain; *p != '\0'; p++)
	{
		if (!g_ascii_isalnum(*p) && *p != '.' && *p != '-' && *p != '_')
			*p = '_';
	}
	encoded = g_uri_escape_string(name, NULL, FALSE);
	return g_strdup_printf("attachment; filename=\"%s\"; filename*=UTF-8''%s", plain, encoded);
}

/*
 * on_media_done:
 *
 * The bytes arrived (decrypted and hash-checked by the library for an
 * encrypted attachment).  The type is sniffed, not taken from the event:
 * only PNG, JPEG, GIF and WebP confirmed by their magic bytes are shown
 * inline; everything else is a download, so a sender can never make the
 * browser render HTML or SVG from this origin.
 */
static void
on_media_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	MediaJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(HtmxResponse) response = NULL;
	g_autofree gchar *declared = NULL;
	g_autofree gchar *mime = NULL;

	bytes = lattice_app_download_media_finish(LATTICE_APP(source), result, &declared, &error);
	if (bytes == NULL)
	{
		g_debug("web: media unavailable: %s", error != NULL ? error->message : "no data");
		response = htmx_response_new_with_content("media unavailable");
		htmx_response_set_status(response, 502);
		htmx_response_set_content_type(response, "text/plain; charset=utf-8");
	}
	else
	{
		mime = lattice_media_sniff_mimetype(bytes, NULL);
		response = htmx_response_new();
		htmx_response_set_bytes(response, bytes);
		htmx_response_set_status(response, 200);
		if (g_str_has_prefix(mime, "image/"))
		{
			htmx_response_set_content_type(response, mime);
			htmx_response_add_header(response, "Content-Disposition", "inline");
		}
		else
		{
			g_autofree gchar *disposition = lattice_web_attachment_disposition(job->filename);

			htmx_response_set_content_type(response, "application/octet-stream");
			htmx_response_add_header(response, "Content-Disposition", disposition);
		}
	}
	htmx_response_complete(job->deferred, response);
	media_job_free(job);
}

/* The item of @event_id in @room_id's timeline or one of its threads. */
static LatticeTimelineItem *
find_event(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *event_id
){
	LatticeTimelineModel *timeline;
	LatticeTimelineItem *item;

	timeline = lattice_app_get_timeline(self->app, room_id);
	item = (timeline != NULL) ? lattice_timeline_model_lookup(timeline, event_id, NULL) : NULL;
	/* a reply in a thread lives in the thread's timeline */
	if (item == NULL)
	{
		GListModel *threads = lattice_app_get_threads(self->app, room_id);
		guint i;

		for (i = 0; item == NULL && threads != NULL && i < g_list_model_get_n_items(threads); i++)
		{
			g_autoptr(LatticeThread) t = g_list_model_get_item(threads, i);
			LatticeTimelineModel *tl = lattice_app_get_thread_timeline(self->app, room_id,
			                                                           lattice_thread_get_root_id(t));

			item = (tl != NULL) ? lattice_timeline_model_lookup(tl, event_id, NULL) : NULL;
		}
	}
	return item;
}

/*
 * handle_room_avatar:
 *
 * GET /avatar?room=ROOM[&event=EVENT]: the picture of a room of the
 * active account (a direct chat's is the other person's), or of the
 * sender of one event there.  As with /media, the address is the
 * library's, never the request's.
 */
static HtmxResponse *
handle_room_avatar(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	const gchar *room_id = lattice_web_valid_id(htmx_request_get_query_param(request, "room"));
	const gchar *event = htmx_request_get_query_param(request, "event");
	const gchar *mxc = NULL;
	HtmxResponse *gate;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	if (room_id == NULL)
		return not_found();
	if (event != NULL)
	{
		LatticeTimelineItem *item = lattice_web_valid_id(event) != NULL ? find_event(self, room_id, event) : NULL;

		mxc = item != NULL ? lattice_timeline_item_get_avatar_mxc(item) : NULL;
	}
	else
	{
		LatticeRoomListItem *room = self->rooms != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;

		mxc = room != NULL ? lattice_room_list_item_get_avatar_mxc(room) : NULL;
	}
	if (mxc == NULL || *mxc == '\0')
		return not_found();
	return lattice_web_picture(self, mxc, LATTICE_WEB_AVATAR_SIZE);
}

/*
 * handle_media:
 *
 * GET /media?room=ROOM&event=EVENT[&thumb=1]: the media of one timeline
 * event of a room the active account holds.  The mxc address comes from
 * the library's timeline item, never from the request, so the frontend
 * is not a proxy for arbitrary media.  thumb=1 (images and stickers
 * only) asks for a server-side thumbnail of the preview size.
 * inline=MXC is an image inside the message's HTML (a custom emoji),
 * served as a small thumbnail only when that exact source is in the
 * event's sanitized HTML.
 */
static HtmxResponse *
handle_media(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *event_id;
	const gchar *mxc;
	LatticeTimelineItem *item;
	LatticeTimelineItemKind kind;
	const gchar *inline_src;
	gboolean thumb;
	guint size = 0;
	MediaJob *job;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	event_id = lattice_web_valid_id(htmx_request_get_query_param(request, "event"));
	if (room_id == NULL || event_id == NULL)
		return not_found();
	item = find_event(self, room_id, event_id);
	if (item == NULL)
		return not_found();
	mxc = lattice_timeline_item_get_media_mxc(item);
	if (mxc == NULL && htmx_request_get_query_param(request, "inline") == NULL)
		return not_found();
	kind = lattice_timeline_item_get_kind(item);
	thumb = g_strcmp0(htmx_request_get_query_param(request, "thumb"), "1") == 0;
	if (thumb && kind != LATTICE_TIMELINE_ITEM_KIND_IMAGE && kind != LATTICE_TIMELINE_ITEM_KIND_STICKER)
		return not_found();
	/* an image inside the message's HTML (a custom emoji): served only if
	 * that exact source is in the event's sanitized HTML */
	inline_src = htmx_request_get_query_param(request, "inline");
	if (inline_src != NULL)
	{
		LatticeRichText *rich = lattice_timeline_item_get_rich_text(item);
		g_autofree gchar *wanted = NULL;

		if (lattice_web_valid_id(inline_src) == NULL || !g_str_has_prefix(inline_src, "mxc://") ||
		    strchr(inline_src, '"') != NULL || rich == NULL || lattice_rich_text_get_html(rich) == NULL)
			return not_found();
		wanted = g_strdup_printf(" src=\"%s\"", inline_src);
		if (strstr(lattice_rich_text_get_html(rich), wanted) == NULL)
			return not_found();
		mxc = inline_src;
		thumb = TRUE;
		size = LATTICE_WEB_INLINE_SIZE;
	}

	job = g_new0(MediaJob, 1);
	job->deferred = htmx_response_new_deferred();
	job->filename = g_strdup(lattice_timeline_item_get_media_filename(item));
	if (mxc == NULL)
		return not_found();
	lattice_app_download_media_async(self->app, mxc, thumb ? (size != 0 ? size : LATTICE_WEB_THUMB_WIDTH) : 0,
	                                 thumb ? (size != 0 ? size : LATTICE_WEB_THUMB_HEIGHT) : 0,
	                                 htmx_response_get_cancellable(job->deferred), on_media_done, job);
	return g_object_ref(job->deferred);
}

/* lattice_web_picture: @mxc, an address the library gave, as a thumbnail. */
HtmxResponse *
lattice_web_picture(
	LatticeWebBackend *self,
	const gchar       *mxc,
	guint              size
){
	MediaJob *job = g_new0(MediaJob, 1);
	g_autoptr(HtmxResponse) deferred = htmx_response_new_deferred();

	job->deferred = g_object_ref(deferred);
	lattice_app_download_media_async(self->app, mxc, size, size, htmx_response_get_cancellable(deferred),
	                                 on_media_done, job);
	return g_steal_pointer(&deferred);
}

/* The timeline's newest rows as an out-of-band swap ("" if there are none). */
static gchar *
timeline_oob(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread
){
	g_autofree gchar *timeline = lattice_web_render_timeline(self, room_id, thread, NULL);

	/* <div id="timeline" ...> becomes an out-of-band swap */
	if (!g_str_has_prefix(timeline, "<div"))
		return g_strdup("");
	return g_strdup_printf("<div hx-swap-oob=\"true\"%s", timeline + strlen("<div"));
}

/*
 * lattice_web_composer_and_timeline:
 *
 * The answer to a composer action: the composer (with @draft and
 * @notice), and the timeline swapped out of band so the local echo or
 * the edit shows at once.
 */
HtmxResponse *
lattice_web_composer_and_timeline(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *notice
){
	g_autofree gchar *composer = lattice_web_render_composer(self, room_id, thread, draft, notice);
	g_autofree gchar *timeline = timeline_oob(self, room_id, thread);

	return lattice_web_html(g_strconcat(composer, timeline, NULL));
}

/*
 * lattice_web_composer_asks:
 *
 * The composer with @draft and @asks, a question's HTML
 * (lattice_web_confirm_ask()).
 */
HtmxResponse *
lattice_web_composer_asks(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *draft,
	const gchar       *asks
){
	return lattice_web_html(lattice_web_render_composer_at(self, room_id, thread, draft, NULL, asks, -1));
}

/*
 * lattice_web_upload_answer:
 *
 * The answer to POST /upload: the line under the form (@notice, or the
 * question @asks), the timeline and the composer's banner (the file may
 * have been the reply).  The composer itself is not in it: somebody may
 * be typing there while a large file is on its way.
 */
HtmxResponse *
lattice_web_upload_answer(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *notice,
	const gchar       *asks
){
	HtmxDiv *line = htmx_div_new();
	g_autofree gchar *head = NULL;
	g_autofree gchar *mode = lattice_web_render_mode(self, room_id, thread, TRUE);
	g_autofree gchar *timeline = timeline_oob(self, room_id, thread);

	htmx_element_set_id(HTMX_ELEMENT(line), "upload-notice");
	lattice_web_dress(line, "upload-notice", asks == NULL ? notice : NULL);
	if (asks != NULL)
		/* our own markup, built through htmx-glib */
		htmx_node_set_html_content(HTMX_NODE(line), asks);
	head = lattice_web_finish(line);
	return lattice_web_html(g_strconcat(head, mode, timeline, NULL));
}

/* @text with "\n" line ends: a browser posts a text box with "\r\n". */
static gchar *
unix_lines(
	const gchar *text
){
	GString *out = g_string_new(text);

	g_string_replace(out, "\r\n", "\n", 0);
	return g_string_free(out, FALSE);
}

/*
 * send_text_again:
 *
 * "Send anyway" for a text (@data): exactly what was refused.  When the
 * box holds something else by now, nothing is sent and the box stays.
 */
static HtmxResponse *
send_text_again(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	LatticeChatController *controller = controller_for(self, room_id, thread);
	const gchar *now = request_body(request);
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *asks = NULL;
	g_autoptr(GError) error = NULL;

	if (now != NULL)
	{
		g_autofree gchar *shown = unix_lines(now);
		g_autofree gchar *asked = unix_lines(data);

		if (g_strcmp0(shown, asked) != 0)
			return lattice_web_composer_and_timeline(self, room_id, thread, now,
			                                         "Nothing was sent: the text is not the one the question was about. "
			                                         "Send it again to be asked anew.");
	}
	if (agreed)
		lattice_web_confirm_agree(self, room_id, thread);
	if (lattice_chat_controller_send_text(controller, data, &feedback, &error))
	{
		lattice_app_set_typing(self->app, room_id, FALSE);
		return lattice_web_composer_and_timeline(self, room_id, thread, NULL, feedback);
	}
	/* somebody else came in between: a new question */
	asks = lattice_web_confirm_ask(self, sid, room_id, thread, "composer", error, send_text_again, g_strdup(data), g_free);
	if (asks != NULL)
		return lattice_web_composer_asks(self, room_id, thread, data, asks);
	return lattice_web_composer_and_timeline(self, room_id, thread, data, error != NULL ? error->message : "not sent");
}

/* The slash commands this page draws itself: /threads. */
static gboolean
on_room_command(
	LatticeChatController *controller,
	const gchar           *command,
	const gchar           *argument,
	gpointer               user_data
){
	(void)controller;
	(void)argument;
	if (g_strcmp0(command, "threads") != 0)
		return FALSE;
	*(gboolean *)user_data = TRUE;
	return TRUE;
}

/* POST /send: what Send means, decided by LatticeChatController. */
static HtmxResponse *
handle_send(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *body;
	g_autofree gchar *feedback = NULL;
	g_autofree gchar *asks = NULL;
	g_autofree gchar *sid = NULL;
	g_autoptr(GError) error = NULL;
	gboolean threads = FALSE;
	gboolean sent;
	gulong command_id;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	if (controller == NULL)
		return not_found();
	body = htmx_request_get_form_value(request, "body");
	command_id = g_signal_connect(controller, "room-command", G_CALLBACK(on_room_command), &threads);
	sent = lattice_chat_controller_send_text(controller, body != NULL ? body : "", &feedback, &error);
	g_signal_handler_disconnect(controller, command_id);
	if (threads)
	{
		/* the list takes the chat pane's place, not the composer's */
		HtmxResponse *response;

		lattice_app_set_typing(self->app, room_id, FALSE);
		lattice_web_widgets_hide(self);
		response = lattice_web_html(lattice_web_render_threads(self, room_id));
		(void)htmx_response_retarget(response, "#chat");
		return response;
	}
	if (!sent)
	{
		/* refused: the text stays in the composer, with the reason, or with
		 * the question and its "Send anyway" */
		sid = request_body(request) != NULL ? lattice_web_request_sid(self, request) : NULL;
		asks = lattice_web_confirm_ask(self, sid, room_id, thread, "composer", error, send_text_again, g_strdup(body),
		                               g_free);
		if (asks != NULL)
			return lattice_web_composer_asks(self, room_id, thread, body, asks);
		return lattice_web_composer_and_timeline(self, room_id, thread, body, error != NULL ? error->message : "not sent");
	}
	lattice_app_set_typing(self->app, room_id, FALSE);
	return lattice_web_composer_and_timeline(self, room_id, thread, NULL, feedback);
}

/* POST /reply: the composer replies to the event. */
static HtmxResponse *
handle_reply(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *event_id;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	event_id = lattice_web_valid_id(param(request, "event"));
	if (controller == NULL || event_id == NULL)
		return not_found();
	if (!lattice_chat_controller_set_reply_to(controller, event_id))
		return lattice_web_html(lattice_web_render_composer(self, room_id, thread, param(request, "body"),
		                                                    "That message cannot be replied to."));
	return lattice_web_html(lattice_web_render_composer(self, room_id, thread, param(request, "body"), NULL));
}

/* POST /edit: the composer edits an own message (its text goes in). */
static HtmxResponse *
handle_edit(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *event_id;
	g_autofree gchar *text = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	event_id = lattice_web_valid_id(param(request, "event"));
	if (controller == NULL || event_id == NULL)
		return not_found();
	if (!lattice_chat_controller_start_edit(controller, event_id, &text))
		return lattice_web_html(lattice_web_render_composer(self, room_id, thread, param(request, "body"),
		                                                    "That message cannot be edited."));
	return lattice_web_html(lattice_web_render_composer(self, room_id, thread, text, NULL));
}

/* POST /cancel: back to the normal composer. */
static HtmxResponse *
handle_cancel(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	gboolean editing;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	if (controller == NULL)
		return not_found();
	editing = lattice_chat_controller_get_editing(controller) != NULL;
	lattice_chat_controller_cancel(controller);
	/* the edited text was the message's, not a draft: drop it */
	return lattice_web_html(lattice_web_render_composer(self, room_id, thread, editing ? NULL : param(request, "body"),
	                                                    NULL));
}

/* POST /react: toggles a reaction; answers with the timeline. */
static HtmxResponse *
handle_react(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *event_id;
	const gchar *key;
	g_autoptr(GError) error = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	event_id = lattice_web_valid_id(param(request, "event"));
	key = lattice_web_valid_id(param(request, "key"));
	if (controller == NULL || event_id == NULL || key == NULL || strlen(key) > MAX_REACTION_KEY)
		return not_found();
	if (!lattice_chat_controller_toggle_reaction(controller, event_id, key, &error))
		lattice_web_set_status(self, error->message);
	return lattice_web_html(lattice_web_render_timeline(self, room_id, thread, NULL));
}

/*
 * handle_vote:
 *
 * POST /vote (room, event, key = the answer id): what a click on that
 * answer means (lattice_chat_controller_vote_poll()); the library refuses
 * an ended poll, an unknown answer or a poll it does not know.
 */
static HtmxResponse *
handle_vote(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *event_id;
	const gchar *answer_id;
	g_autoptr(GError) error = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	event_id = lattice_web_valid_id(param(request, "event"));
	answer_id = lattice_web_valid_id(param(request, "key"));
	if (controller == NULL || event_id == NULL || answer_id == NULL)
		return not_found();
	if (!lattice_chat_controller_vote_poll(controller, event_id, answer_id, &error))
		lattice_web_set_status(self, error->message);
	return lattice_web_html(lattice_web_render_timeline(self, room_id, thread, NULL));
}

/* POST /endpoll (room, event): ends the poll, if the library allows it. */
static HtmxResponse *
handle_endpoll(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *gate;
	LatticeChatController *controller;
	const gchar *room_id;
	const gchar *thread;
	const gchar *event_id;
	g_autoptr(GError) error = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if ((gate = gated(self)) != NULL)
		return gate;
	room_id = request_room(self, request);
	thread = request_thread(self, request, room_id);
	controller = controller_for(self, room_id, thread);
	event_id = lattice_web_valid_id(param(request, "event"));
	if (controller == NULL || event_id == NULL)
		return not_found();
	if (!lattice_chat_controller_end_poll(controller, event_id, &error))
		lattice_web_set_status(self, error->message);
	return lattice_web_html(lattice_web_render_timeline(self, room_id, thread, NULL));
}

/* ── the app lock ────────────────────────────────────────────────────── */

static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_WEB_BACKEND(user_data);
	self->unlock_busy = FALSE;
	g_clear_pointer(&self->unlock_error, g_free);
	if (!lattice_app_lock_unlock_finish(LATTICE_APP_LOCK(source), result, &error))
		self->unlock_error = g_strdup(error->message);
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
	g_object_unref(self);
}

/* POST /unlock: the PIN or passphrase goes to LatticeAppLock and is wiped. */
static HtmxResponse *
handle_unlock(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	LatticeAppLock *lock;
	gchar *secret;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	lock = lattice_app_get_app_lock(self->app);
	if (lock == NULL || !lattice_app_lock_get_locked(lock) || self->unlock_busy)
		return see_page();
	secret = g_strdup(htmx_request_get_form_value(request, "secret"));
	if (secret == NULL)
		return see_page();
	self->unlock_busy = TRUE;
	lattice_app_lock_unlock_async(lock, secret, NULL, on_unlocked, g_object_ref(self));
	lattice_secret_free(secret);
	return see_page();
}

/* ── the passphrase prompt (LatticeSecretPrompt) ─────────────────────── */

#define LATTICE_TYPE_WEB_PROMPT (lattice_web_prompt_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWebPrompt, lattice_web_prompt, LATTICE, WEB_PROMPT, GObject)

struct _LatticeWebPrompt
{
	GObject            parent_instance;
	LatticeWebBackend *backend;   /* weak */
};

static void lattice_web_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeWebPrompt, lattice_web_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_web_prompt_iface_init))

/* The library asks: the page shows the passphrase gate until answered. */
static void
prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeWebPrompt *self;
	LatticeWebBackend *backend;
	GTask *task;

	self = LATTICE_WEB_PROMPT(prompt);
	backend = self->backend;
	task = g_task_new(prompt, cancellable, callback, user_data);
	if (backend == NULL || backend->pass_task != NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "already asking");
		g_object_unref(task);
		return;
	}
	backend->pass_task = task;
	backend->pass_create = create;
	g_free(backend->pass_title);
	backend->pass_title = g_strdup(title != NULL ? title : "Unlock lattice");
	g_free(backend->pass_description);
	backend->pass_description = g_strdup(description);
	g_clear_pointer(&backend->pass_error, g_free);
	backend->rooms_dirty = TRUE;
	lattice_web_queue_push(backend, NULL);
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_web_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

static void
lattice_web_prompt_class_init(
	LatticeWebPromptClass *klass
){
	(void)klass;
}

static void
lattice_web_prompt_init(
	LatticeWebPrompt *self
){
	(void)self;
}

/* Ends the question: @answer (taken, wiped by whoever frees it) or a cancel. */
static void
pass_finish(
	LatticeWebBackend *self,
	gchar             *answer
){
	GTask *task;

	task = g_steal_pointer(&self->pass_task);
	if (task == NULL)
	{
		lattice_secret_free(answer);
		return;
	}
	if (answer != NULL)
		g_task_return_pointer(task, answer, (GDestroyNotify)lattice_secret_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no passphrase given");
	g_object_unref(task);
}

/* lattice_web_passphrase_cancel: ends the library's question without an answer. */
void
lattice_web_passphrase_cancel(
	LatticeWebBackend *self
){
	pass_finish(self, NULL);
}

/* POST /passphrase: answers the library's question. */
static HtmxResponse *
handle_passphrase(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	const gchar *first;
	const gchar *second;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (self->pass_task == NULL || app_locked(self))
		return see_page();
	first = htmx_request_get_form_value(request, "passphrase");
	second = htmx_request_get_form_value(request, "passphrase2");
	g_clear_pointer(&self->pass_error, g_free);
	if (first == NULL || *first == '\0')
		self->pass_error = g_strdup("Enter the passphrase.");
	else if (self->pass_create && g_strcmp0(first, second) != 0)
		self->pass_error = g_strdup("The two passphrases differ.");
	else
		pass_finish(self, g_strdup(first));
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
	return see_page();
}

/* ── the notifier ────────────────────────────────────────────────────── */

#define LATTICE_TYPE_WEB_NOTIFIER (lattice_web_notifier_get_type ())
G_DECLARE_FINAL_TYPE(LatticeWebNotifier, lattice_web_notifier, LATTICE, WEB_NOTIFIER, GObject)

struct _LatticeWebNotifier
{
	GObject            parent_instance;
	LatticeWebBackend *backend;   /* weak */
};

static void lattice_web_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeWebNotifier, lattice_web_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, lattice_web_notifier_iface_init))

/* A status line; the body is NULL unless the library allows it. */
static gboolean
notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeWebNotifier *self;
	const gchar *body;
	g_autofree gchar *line = NULL;

	(void)error;
	self = LATTICE_WEB_NOTIFIER(notifier);
	if (self->backend == NULL)
		return FALSE;
	body = lattice_notification_get_body(notification);
	line = g_strdup_printf("%s: %s", lattice_notification_get_title(notification), body != NULL ? body : "New message");
	lattice_web_set_status(self->backend, line);
	return TRUE;
}

static void
lattice_web_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = notifier_show;
}

static void
lattice_web_notifier_class_init(
	LatticeWebNotifierClass *klass
){
	(void)klass;
}

static void
lattice_web_notifier_init(
	LatticeWebNotifier *self
){
	(void)self;
}

/* ── accounts and sign-in ────────────────────────────────────────────── */

static void on_signin_open_uri(LatticeAccount *account, const gchar *uri, gpointer user_data);

static void
signin_done(
	LatticeWebBackend *self,
	const gchar       *error
){
	self->signin_busy = FALSE;
	g_free(self->signin_error);
	self->signin_error = g_strdup(error);
	g_clear_pointer(&self->signin_uri, g_free);
	/* only the handler this file added: a session followed elsewhere stays */
	if (self->signin_account != NULL)
		g_signal_handlers_disconnect_by_func(self->signin_account, on_signin_open_uri, self);
	if (self->signin_password != NULL)
		lattice_secret_free(g_steal_pointer(&self->signin_password));
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

static void
on_logged_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_WEB_BACKEND(user_data);
	if (!lattice_account_login_finish(LATTICE_ACCOUNT(source), result, &error))
		signin_done(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
	else
	{
		g_autofree gchar *label = lattice_account_get_label(LATTICE_ACCOUNT(source));
		g_autofree gchar *line = g_strdup_printf("signed in as %s", label);

		signin_done(self, NULL);
		lattice_web_set_status(self, line);
	}
	g_clear_object(&self->signin_account);
	g_object_unref(self);
}

/*
 * on_signin_open_uri:
 *
 * The library's SSO or OIDC address (the homeserver's or provider's
 * page, with lattice's loopback redirect and random state): the gate
 * shows it as a link to open; a browser cannot be opened for the user
 * from here.  Only http(s) addresses are shown.
 */
static void
on_signin_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)account;
	g_clear_pointer(&self->signin_uri, g_free);
	if (uri != NULL && (g_str_has_prefix(uri, "https://") || g_str_has_prefix(uri, "http://")))
		self->signin_uri = g_strdup(uri);
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* The secret store is open: make the account, sign in, wipe the password. */
static void
on_unlocked_for_signin(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;
	LatticeHomeserver *hs;
	LatticeAccount *account;

	self = LATTICE_WEB_BACKEND(user_data);
	hs = g_object_get_data(G_OBJECT(self), "lattice-web-homeserver");
	if (!lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error) || hs == NULL)
	{
		signin_done(self, error != NULL ? error->message : "the homeserver went away");
		g_object_set_data(G_OBJECT(self), "lattice-web-homeserver", NULL);
		g_object_unref(self);
		return;
	}
	account = lattice_account_manager_new_account(LATTICE_ACCOUNT_MANAGER(source),
	                                              lattice_homeserver_get_base_url(hs), &error);
	g_object_set_data(G_OBJECT(self), "lattice-web-homeserver", NULL);
	if (account == NULL)
	{
		signin_done(self, error->message);
		g_object_unref(self);
		return;
	}
	g_clear_object(&self->signin_account);
	self->signin_account = account;
	/* our reference passes on to on_logged_in() */
	if (self->signin_oidc || self->signin_idp != NULL)
	{
		/* the library listens on 127.0.0.1 and says what to open */
		g_signal_connect(account, "open-uri", G_CALLBACK(on_signin_open_uri), self);
		if (self->signin_oidc)
			lattice_account_login_oidc_async(account, self->signin_cancel, on_logged_in, self);
		else
			lattice_account_login_sso_async(account, g_strcmp0(self->signin_idp, "") == 0 ? NULL : self->signin_idp,
			                                self->signin_cancel, on_logged_in, self);
		return;
	}
	lattice_account_login_password_async(account, self->signin_user, self->signin_password,
	                                     self->signin_cancel, on_logged_in, self);
	lattice_secret_free(g_steal_pointer(&self->signin_password));
}

static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;
	LatticeHomeserver *hs;

	self = LATTICE_WEB_BACKEND(user_data);
	hs = lattice_account_manager_probe_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	if (hs == NULL)
	{
		signin_done(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
		g_object_unref(self);
		return;
	}
	/* "other ways to sign in": keep the server and show its methods */
	if (self->signin_password == NULL && !self->signin_oidc && self->signin_idp == NULL)
	{
		g_clear_object(&self->signin_hs);
		self->signin_hs = hs;
		if (!lattice_homeserver_supports_sso(hs) && !lattice_homeserver_supports_oidc(hs))
			signin_done(self, "This server offers no single sign-on; sign in with a password.");
		else
			signin_done(self, NULL);
		g_object_unref(self);
		return;
	}
	if (self->signin_password != NULL && !lattice_homeserver_supports_password(hs))
	{
		g_object_unref(hs);
		signin_done(self, "This server offers no password sign-in; try the other ways to sign in.");
		g_object_unref(self);
		return;
	}
	g_object_set_data_full(G_OBJECT(self), "lattice-web-homeserver", hs, g_object_unref);
	/* our reference passes on */
	lattice_account_manager_unlock_async(LATTICE_ACCOUNT_MANAGER(source), self->signin_cancel,
	                                     on_unlocked_for_signin, self);
}

/*
 * handle_signin_options:
 *
 * POST /signin/options (server): probes the homeserver and shows what
 * else it offers: one button per SSO identity provider, and OIDC.
 */
static HtmxResponse *
handle_signin_options(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	const gchar *server;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (lattice_app_get_demo(self->app) || self->signin_busy || app_locked(self) || !lattice_web_needs_gate(self))
		return see_page();
	server = lattice_web_valid_id(htmx_request_get_form_value(request, "server"));
	g_clear_pointer(&self->signin_error, g_free);
	if (server == NULL)
	{
		self->signin_error = g_strdup("Fill in the homeserver.");
		return see_page();
	}
	g_free(self->signin_server);
	self->signin_server = g_strdup(server);
	if (self->signin_password != NULL)
		lattice_secret_free(g_steal_pointer(&self->signin_password));
	g_clear_pointer(&self->signin_idp, g_free);
	self->signin_oidc = FALSE;
	g_clear_object(&self->signin_hs);
	self->signin_busy = TRUE;
	g_clear_object(&self->signin_cancel);
	self->signin_cancel = g_cancellable_new();
	lattice_account_manager_probe_async(lattice_app_get_accounts(self->app), server, self->signin_cancel, on_probed,
	                                    g_object_ref(self));
	return see_page();
}

/*
 * handle_signin_sso:
 *
 * POST /signin/sso (idp, or method=oidc): signs in on the probed server
 * that way.  The identity provider must be one the server listed.
 */
static HtmxResponse *
handle_signin_sso(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	const gchar *idp;
	gboolean oidc;
	GListModel *idps;
	gboolean known;
	guint i;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (lattice_app_get_demo(self->app) || self->signin_busy || app_locked(self) || !lattice_web_needs_gate(self) ||
	    self->signin_hs == NULL)
		return see_page();
	oidc = g_strcmp0(htmx_request_get_form_value(request, "method"), "oidc") == 0;
	idp = htmx_request_get_form_value(request, "idp");
	g_clear_pointer(&self->signin_error, g_free);
	if (oidc && !lattice_homeserver_supports_oidc(self->signin_hs))
		return see_page();
	if (!oidc)
	{
		if (!lattice_homeserver_supports_sso(self->signin_hs))
			return see_page();
		/* "" is the server's choice; anything else must be listed */
		known = idp != NULL && *idp == '\0';
		idps = lattice_homeserver_get_identity_providers(self->signin_hs);
		for (i = 0; !known && idp != NULL && idps != NULL && i < g_list_model_get_n_items(idps); i++)
		{
			g_autoptr(LatticeIdentityProvider) p = g_list_model_get_item(idps, i);

			known = g_strcmp0(lattice_identity_provider_get_id(p), idp) == 0;
		}
		if (!known)
			return see_page();
	}
	g_free(self->signin_idp);
	self->signin_idp = oidc ? NULL : g_strdup(idp);
	self->signin_oidc = oidc;
	self->signin_busy = TRUE;
	g_clear_object(&self->signin_cancel);
	self->signin_cancel = g_cancellable_new();
	g_object_set_data_full(G_OBJECT(self), "lattice-web-homeserver", g_object_ref(self->signin_hs), g_object_unref);
	lattice_account_manager_unlock_async(lattice_app_get_accounts(self->app), self->signin_cancel,
	                                     on_unlocked_for_signin, g_object_ref(self));
	return see_page();
}

/* ── sign in with a QR code ──────────────────────────────────────────── */

/* Every step of the QR sign-in: the gate reloads (it shows the state). */
static void
on_qr_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)object;
	(void)pspec;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/*
 * on_qr_finished:
 *
 * Done: the new account is the manager's and the gate goes.  Failed: the
 * attempt stays so the gate shows the library's reason, until Back.
 */
static void
on_qr_finished(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	if (lattice_qr_login_finish(LATTICE_QR_LOGIN(source), result, &error))
	{
		if (self->signin_qr != NULL)
			g_signal_handlers_disconnect_by_data(self->signin_qr, self);
		g_clear_object(&self->signin_qr);
		signin_done(self, NULL);
		lattice_web_set_status(self, "signed in with a QR code");
	}
	else
	{
		self->signin_busy = FALSE;
		self->rooms_dirty = TRUE;
		lattice_web_queue_push(self, NULL);
	}
	g_object_unref(self);
}

/* The store is open: show the code and wait for the other device. */
static void
on_unlocked_for_qr(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	if (!lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error) ||
	    self->signin_qr == NULL)
	{
		g_clear_object(&self->signin_qr);
		signin_done(self, error != NULL ? error->message : "the sign-in was cancelled");
		g_object_unref(self);
		return;
	}
	/* this device shows the code (no scanned bytes); our reference passes on */
	lattice_qr_login_start_async(self->signin_qr, NULL, self->signin_cancel, on_qr_finished, self);
}

/*
 * handle_signin_qr:
 *
 * POST /signin/qr: sign in as a new session of an account signed in on
 * another device, which scans the code this page shows.  Only for a
 * probed server that offers it (lattice_homeserver_supports_qr_login()).
 */
static HtmxResponse *
handle_signin_qr(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;

	(void)request;
	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (lattice_app_get_demo(self->app) || self->signin_busy || app_locked(self) || !lattice_web_needs_gate(self) ||
	    self->signin_hs == NULL || !lattice_homeserver_supports_qr_login(self->signin_hs))
		return see_page();
	g_clear_pointer(&self->signin_error, g_free);
	g_clear_object(&self->signin_qr);
	self->signin_qr = lattice_qr_login_new_sign_in(lattice_app_get_accounts(self->app),
	                                               lattice_homeserver_get_base_url(self->signin_hs), &error);
	if (self->signin_qr == NULL)
	{
		self->signin_error = g_strdup(error->message);
		return see_page();
	}
	g_signal_connect(self->signin_qr, "notify", G_CALLBACK(on_qr_state), self);
	self->signin_busy = TRUE;
	g_clear_object(&self->signin_cancel);
	self->signin_cancel = g_cancellable_new();
	lattice_account_manager_unlock_async(lattice_app_get_accounts(self->app), self->signin_cancel, on_unlocked_for_qr,
	                                     g_object_ref(self));
	return see_page();
}

/* POST /signin/qr/code (code): the two digits the other device shows. */
static HtmxResponse *
handle_signin_qr_code(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	const gchar *value;
	g_autofree gchar *trimmed = NULL;
	guint64 code;
	g_autoptr(GError) error = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (app_locked(self) || self->signin_qr == NULL ||
	    lattice_qr_login_get_state(self->signin_qr) != LATTICE_QR_LOGIN_STATE_CONFIRM_CODE)
		return see_page();
	value = htmx_request_get_form_value(request, "code");
	g_clear_pointer(&self->signin_error, g_free);
	trimmed = (value != NULL) ? g_strstrip(g_strndup(value, 16)) : NULL;
	if (trimmed == NULL || !g_ascii_string_to_unsigned(trimmed, 10, 0, 99, &code, NULL))
	{
		self->signin_error = g_strdup("Type the two digits the other device shows.");
		return see_page();
	}
	if (!lattice_qr_login_confirm_check_code(self->signin_qr, (guint)code, &error))
		self->signin_error = g_strdup(error->message);
	return see_page();
}

/* POST /signin/qr/cancel: stops (or, after a failure, leaves) the QR sign-in. */
static HtmxResponse *
handle_signin_qr_cancel(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;

	(void)request;
	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (app_locked(self))
		return see_page();
	if (self->signin_qr != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->signin_qr, self);
		lattice_qr_login_cancel(self->signin_qr);
		g_clear_object(&self->signin_qr);
	}
	if (self->signin_cancel != NULL)
		g_cancellable_cancel(self->signin_cancel);
	self->signin_busy = FALSE;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
	return see_page();
}

/*
 * POST /signin/cancel: stops waiting for the browser.  The sign-in form
 * is back at once: the page this redirects to must not still offer the
 * identity provider's link.  The cancelled operation finishes later with
 * signin_done(NULL) again, which changes nothing then.
 */
static HtmxResponse *
handle_signin_cancel(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;

	(void)request;
	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (app_locked(self))
		return see_page();
	if (self->signin_cancel != NULL)
		g_cancellable_cancel(self->signin_cancel);
	if (self->signin_busy)
		signin_done(self, NULL);
	return see_page();
}

/* POST /signin: homeserver, user and password; the rest is the library's. */
static HtmxResponse *
handle_signin(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	const gchar *server;
	const gchar *user;
	const gchar *password;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (lattice_app_get_demo(self->app) || self->signin_busy || app_locked(self) || !lattice_web_needs_gate(self))
		return see_page();
	server = lattice_web_valid_id(htmx_request_get_form_value(request, "server"));
	user = lattice_web_valid_id(htmx_request_get_form_value(request, "user"));
	password = htmx_request_get_form_value(request, "password");
	g_clear_pointer(&self->signin_error, g_free);
	if (server == NULL || user == NULL || password == NULL || *password == '\0')
	{
		self->signin_error = g_strdup("Fill in the homeserver, the user and the password.");
		return see_page();
	}
	g_free(self->signin_server);
	self->signin_server = g_strdup(server);
	g_free(self->signin_user);
	self->signin_user = g_strdup(user);
	if (self->signin_password != NULL)
		lattice_secret_free(self->signin_password);
	self->signin_password = g_strdup(password);
	g_clear_pointer(&self->signin_idp, g_free);
	self->signin_oidc = FALSE;
	self->signin_busy = TRUE;
	g_clear_object(&self->signin_cancel);
	self->signin_cancel = g_cancellable_new();
	lattice_account_manager_probe_async(lattice_app_get_accounts(self->app), server, self->signin_cancel, on_probed,
	                                    g_object_ref(self));
	return see_page();
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeWebBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_WEB_BACKEND(user_data);
	if (!lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		/* a wrong passphrase may be tried again; our reference passes on */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_DENIED) && self->app != NULL)
		{
			lattice_web_set_status(self, "wrong passphrase");
			lattice_account_manager_load_async(LATTICE_ACCOUNT_MANAGER(source), NULL, on_loaded, self);
			return;
		}
		if (self->app != NULL)
		{
			if (lattice_web_device_load_failed(self, error))
			{
				g_object_unref(self);
				return;
			}
			if (self->locked_out == LATTICE_WEB_LOCKED_OUT_NO)
				lattice_web_set_status(self, error->message);
		}
	}
	self->loaded = TRUE;
	if (self->app != NULL)
	{
		self->rooms_dirty = TRUE;
		lattice_web_queue_push(self, NULL);
	}
	g_object_unref(self);
}

/* lattice_web_accounts_load: opens the secret store and loads what is in it. */
void
lattice_web_accounts_load(
	LatticeWebBackend *self
){
	self->loaded = FALSE;
	self->locked_out = LATTICE_WEB_LOCKED_OUT_NO;
	self->device_again = FALSE;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
	lattice_account_manager_load_async(lattice_app_get_accounts(self->app), NULL, on_loaded, g_object_ref(self));
}

/*
 * lattice_web_accounts_start:
 *
 * Outside the demo: the prompt and the notifier go to the library and
 * the stored accounts load; the sign-in gate shows until one is signed
 * in.
 */
void
lattice_web_accounts_start(
	LatticeWebBackend *self
){
	LatticeAccountManager *manager;
	LatticeWebPrompt *prompt;
	LatticeWebNotifier *notifier;

	if (lattice_app_get_demo(self->app))
	{
		self->loaded = TRUE;
		return;
	}
	manager = lattice_app_get_accounts(self->app);
	prompt = g_object_new(LATTICE_TYPE_WEB_PROMPT, NULL);
	prompt->backend = self;
	notifier = g_object_new(LATTICE_TYPE_WEB_NOTIFIER, NULL);
	notifier->backend = self;
	self->prompt = G_OBJECT(prompt);
	self->notifier = G_OBJECT(notifier);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	lattice_app_set_notifier(self->app, LATTICE_NOTIFIER(notifier));
	lattice_web_device_start(self);
	lattice_web_accounts_load(self);
}

/* Undoes lattice_web_accounts_start() before the frontend goes away. */
void
lattice_web_accounts_stop(
	LatticeWebBackend *self
){
	if (self->signin_cancel != NULL)
		g_cancellable_cancel(self->signin_cancel);
	g_clear_object(&self->signin_cancel);
	pass_finish(self, NULL);
	lattice_web_device_stop(self);
	if (self->prompt != NULL)
	{
		LATTICE_WEB_PROMPT(self->prompt)->backend = NULL;
		lattice_account_manager_set_secret_prompt(lattice_app_get_accounts(self->app), NULL);
	}
	if (self->notifier != NULL)
	{
		LATTICE_WEB_NOTIFIER(self->notifier)->backend = NULL;
		lattice_app_set_notifier(self->app, NULL);
	}
	g_clear_object(&self->prompt);
	g_clear_object(&self->notifier);
}

/*
 * lattice_web_routes_register:
 *
 * The chat, sign-in, passphrase and unlock routes.
 */
void
lattice_web_routes_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/rooms", handle_rooms, self);
	htmx_router_post(router, "/groups/toggle", handle_group_toggle, self);
	htmx_router_get(router, "/chat", handle_chat, self);
	htmx_router_get(router, "/timeline", handle_timeline, self);
	htmx_router_post(router, "/read", handle_read, self);
	htmx_router_get(router, "/media", handle_media, self);
	htmx_router_get(router, "/avatar", handle_room_avatar, self);
	htmx_router_get(router, "/thread", handle_thread, self);
	htmx_router_get(router, "/complete", handle_complete, self);
	htmx_router_get(router, "/room-settings", handle_room_settings, self);
	htmx_router_post(router, "/room/name", handle_room_change, self);
	htmx_router_post(router, "/room/topic", handle_room_change, self);
	htmx_router_post(router, "/room/notify", handle_room_change, self);
	htmx_router_post(router, "/room/join-rule", handle_room_change, self);
	htmx_router_post(router, "/room/history", handle_room_change, self);
	htmx_router_post(router, "/room/encrypt", handle_room_change, self);
	htmx_router_post(router, "/room/leave", handle_room_change, self);
	htmx_router_post(router, "/complete/apply", handle_complete_apply, self);
	htmx_router_get(router, "/threads", handle_threads, self);
	htmx_router_get(router, "/security", handle_security, self);
	htmx_router_post(router, "/verify", handle_verify, self);
	htmx_router_get(router, "/verify/ask", handle_verify_ask, self);
	htmx_router_post(router, "/verify/later", handle_verify_later, self);
	htmx_router_post(router, "/verification", handle_verification, self);
	htmx_router_post(router, "/send", handle_send, self);
	htmx_router_post(router, "/reply", handle_reply, self);
	htmx_router_post(router, "/edit", handle_edit, self);
	htmx_router_post(router, "/cancel", handle_cancel, self);
	htmx_router_post(router, "/react", handle_react, self);
	htmx_router_post(router, "/vote", handle_vote, self);
	htmx_router_post(router, "/endpoll", handle_endpoll, self);
	htmx_router_post(router, "/signin", handle_signin, self);
	htmx_router_post(router, "/signin/options", handle_signin_options, self);
	htmx_router_post(router, "/signin/sso", handle_signin_sso, self);
	htmx_router_post(router, "/signin/cancel", handle_signin_cancel, self);
	htmx_router_post(router, "/signin/qr", handle_signin_qr, self);
	htmx_router_post(router, "/signin/qr/code", handle_signin_qr_code, self);
	htmx_router_post(router, "/signin/qr/cancel", handle_signin_qr_cancel, self);
	htmx_router_post(router, "/passphrase", handle_passphrase, self);
	htmx_router_post(router, "/unlock", handle_unlock, self);
	lattice_web_device_register(self, router);
	lattice_web_account_register(self, router);
	lattice_web_widgets_register(self, router);
	lattice_web_query_register(self, router);
	lattice_web_ai_register(self, router);
	lattice_web_picker_register(self, router);
	lattice_web_actions_register(self, router);
	lattice_web_confirm_register(self, router);
}
