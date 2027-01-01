/* lattice-web-backend.c - the browser frontend: server, guard, events
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * LatticeWebBackend runs an htmx-glib HtmxServer on web.listen:web.port
 * (127.0.0.1:8765 by default) and serves the HTMX interface rendered by
 * lattice-web-render.c.  Everything in front of a route is in this file,
 * in the order a request meets it:
 *
 *   1. request size (soup's got-headers, before the body is read):
 *      a declared body over the route's limit (POST /upload:
 *      lattice_web_upload_bound(), else web.max_request_kb), or a chunked
 *      one, is answered 413; a body within /upload's limit but over
 *      web.max_request_kb, without a session, 401.  Both on a connection
 *      taken from libsoup, which then stops reading (refuse_request()).
 *      htmx-glib's own cap, the largest body any route takes, is the
 *      second net;
 *   2. security headers on every answer, streams included: a strict
 *      Content-Security-Policy (no inline script or style, nothing from
 *      another origin), nosniff, no referrer to others, no framing, no caching;
 *   3. the Host check: on loopback the listener answers only to this
 *      run's private name (lattice_net_new_private_host(),
 *      lattice_net_host_is_name()), so its cookie is no other port's and
 *      DNS rebinding finds nothing; off loopback,
 *      lattice_net_host_is_allowed();
 *   4. authentication: a per-launch access token from the kernel
 *      (htmx_secret_new_hex()), printed to the terminal and never put in
 *      a page.  GET /login?token=... or the token form trades it for a
 *      session id in an HttpOnly, SameSite=Strict cookie; every other
 *      route but the static files needs that session;
 *   5. CSRF: every POST carries the session's HtmxCsrf token (the
 *      X-CSRF-Token header htmx sends from hx-headers, or the _csrf
 *      field) and, when the browser sends one, an Origin naming this
 *      listener.
 *
 * Live updates are server-sent events on /events (HtmxSseConnection):
 * "rooms" when the room list changes, "timeline" with a room id when
 * that room's timeline does, "me" when the account's picture does, "theme" when the theme changes, "widgets"
 * when a shown widget or the room info changed, "query" when the query
 * pane's state did, "ai" when the AI pane's did and "ai-delta" with
 * each piece of an answer being written (text, appended as text).  The page's
 * own script (data/web/lattice.js, served from here) turns them into
 * htmx refreshes; nothing is ever evaluated from the stream.
 */

#include "lattice-web-private.h"
#include "../clients.h"

#include <glib-unix.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* The stylesheet, script and htmx itself, compiled in (GResource). */
#define WEB_RESOURCE_PREFIX "/org/lattice/web/"

/* How long changes are gathered before one push goes out, in ms. */
#define PUSH_DELAY_MS (60)

/* How long, and how much, a refused client may go on before the close. */
#define REFUSAL_LINGER_SECONDS (2)
#define REFUSAL_LINGER_BYTES   ((gsize)1024 * 1024)

/*
 * The headers every answer carries, name and value.  The policy is strict:
 * same-origin script, style, images and connections; no inline code, no
 * plugins, no framing.
 */
static const gchar *const security_headers[][2] = {
	{ "Content-Security-Policy",
	  "default-src 'none'; script-src 'self'; style-src 'self'; img-src 'self'; "
	  "connect-src 'self'; form-action 'self'; frame-ancestors 'none'; base-uri 'none'" },
	{ "X-Content-Type-Options", "nosniff" },
	/* nothing for another origin.  Not "no-referrer": with it WebKit sends
	 * "Origin: null" with our own forms, which origin_is_ours() refuses */
	{ "Referrer-Policy", "same-origin" },
	{ "X-Frame-Options", "DENY" },
	{ "Cross-Origin-Opener-Policy", "same-origin" },
	{ "Cross-Origin-Resource-Policy", "same-origin" },
	{ "Permissions-Policy", "camera=(), microphone=(), geolocation=()" },
	{ "Cache-Control", "no-store" },
};

G_DEFINE_FINAL_TYPE(LatticeWebBackend, lattice_web_backend, LATTICE_TYPE_BACKEND)

/* ── small helpers ───────────────────────────────────────────────────── */

/*
 * lattice_web_html:
 *
 * An HTML answer from @html (taken).  Every dynamic answer is no-store,
 * so a decrypted message never lands in the browser's disk cache.
 */
HtmxResponse *
lattice_web_html(
	gchar *html
){
	HtmxResponse *response;

	response = htmx_response_new_with_content(html != NULL ? html : "");
	htmx_response_set_content_type(response, "text/html; charset=utf-8");
	g_free(html);
	return response;
}

/* A short plain-text answer with @status. */
static HtmxResponse *
plain_status(
	guint        status,
	const gchar *text
){
	HtmxResponse *response;

	response = htmx_response_new_with_content(text);
	htmx_response_set_status(response, status);
	htmx_response_set_content_type(response, "text/plain; charset=utf-8");
	return response;
}

/*
 * lattice_web_set_status:
 *
 * The one-line notice under the room list (a notification, a sign-in
 * result).  Plain text; the page escapes it.
 */
void
lattice_web_set_status(
	LatticeWebBackend *self,
	const gchar       *status
){
	g_free(self->status);
	self->status = g_strdup(status);
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* ── server-sent events ──────────────────────────────────────────────── */

/* Sends @event (with @data) to every open /events stream. */
static void
broadcast(
	LatticeWebBackend *self,
	const gchar       *event,
	const gchar       *data
){
	guint i;

	for (i = 0; i < self->streams->len; i++)
	{
		HtmxSseConnection *conn = g_ptr_array_index(self->streams, i);

		if (htmx_sse_connection_is_connected(conn))
			htmx_sse_connection_send_event(conn, event, data, NULL);
	}
}

/*
 * push_gate:
 *
 * Tells the open pages which gate there is (a "gate" event with
 * lattice_web_gate_state()) when it is another one than they were told
 * last; a page that shows something else loads itself again.
 *
 * Returns: %TRUE while there is a gate
 */
static gboolean
push_gate(
	LatticeWebBackend *self
){
	g_autofree gchar *state = lattice_web_gate_state(self);
	gboolean closed = lattice_web_needs_gate(self);

	/* what somebody agreed to before the lock closed is not agreed after */
	if (closed)
		lattice_web_confirm_drop_all(self);
	if (g_strcmp0(state, self->gate_state) != 0)
	{
		broadcast(self, "gate", state);
		g_free(self->gate_state);
		self->gate_state = g_steal_pointer(&state);
	}
	return closed;
}

/* The gathered changes go out as one event each. */
static gboolean
push_now(
	gpointer user_data
){
	LatticeWebBackend *self;
	GHashTableIter iter;
	gpointer key;

	self = LATTICE_WEB_BACKEND(user_data);
	self->push_id = 0;
	if (self->theme_dirty)
		broadcast(self, "theme", "1");
	self->theme_dirty = FALSE;
	/* behind the gate no page hears which room moved, or that anything
	 * did; when it opens, every page is loaded anew */
	if (push_gate(self))
	{
		g_hash_table_remove_all(self->dirty);
		self->rooms_dirty = FALSE;
		self->security_dirty = FALSE;
		self->widgets_dirty = FALSE;
		self->query_dirty = FALSE;
		self->ai_dirty = FALSE;
		self->picker_dirty = FALSE;
		return G_SOURCE_REMOVE;
	}
	if (self->rooms_dirty)
		broadcast(self, "rooms", "1");
	if (self->me_dirty)
		broadcast(self, "me", "1");
	self->me_dirty = FALSE;
	if (self->security_dirty)
		broadcast(self, "security", "1");
	if (self->widgets_dirty)
		broadcast(self, "widgets", "1");
	if (self->query_dirty)
		broadcast(self, "query", "1");
	if (self->ai_dirty)
		broadcast(self, "ai", "1");
	if (self->picker_dirty)
		broadcast(self, "picker", "1");
	g_hash_table_iter_init(&iter, self->dirty);
	while (g_hash_table_iter_next(&iter, &key, NULL))
		broadcast(self, "timeline", key);
	g_hash_table_remove_all(self->dirty);
	self->rooms_dirty = FALSE;
	self->security_dirty = FALSE;
	self->widgets_dirty = FALSE;
	self->query_dirty = FALSE;
	self->ai_dirty = FALSE;
	self->picker_dirty = FALSE;
	return G_SOURCE_REMOVE;
}

/* GET /gate: which gate there is, for a browser without server-sent events. */
static HtmxResponse *
handle_gate(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	g_autofree gchar *state = lattice_web_gate_state(LATTICE_WEB_BACKEND(user_data));

	(void)request;
	(void)params;
	return plain_status(200, state);
}

/*
 * lattice_web_queue_push:
 *
 * Marks @room_id's timeline (or, with %NULL, only what is already marked)
 * as changed; a push follows shortly, so a burst of sync is one refresh.
 */
void
lattice_web_queue_push(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	if (room_id != NULL)
		g_hash_table_add(self->dirty, g_strdup(room_id));
	if (self->push_id == 0 && self->loop != NULL)
		self->push_id = g_timeout_add(PUSH_DELAY_MS, push_now, self);
}

static void
on_stream_closed(
	HtmxSseConnection *conn,
	gpointer           user_data
){
	LatticeWebBackend *self;

	self = LATTICE_WEB_BACKEND(user_data);
	g_signal_handlers_disconnect_by_data(conn, self);
	g_ptr_array_remove(self->streams, conn);
	/* no page left open: its widgets stop refreshing */
	if (self->streams->len == 0)
		lattice_web_widgets_hide(self);
}

/* GET /events: one stream per open page; it owns nothing but itself. */
static HtmxResponse *
handle_events(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxSseConnection *conn;
	SoupServerMessage *msg;
	g_autofree gchar *state = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	msg = htmx_request_get_message(request);
	if (msg == NULL)
		return plain_status(400, "no connection");
	conn = htmx_sse_connection_new(msg);
	g_signal_connect(conn, "closed", G_CALLBACK(on_stream_closed), self);
	/* the array holds the reference; "closed" drops it */
	g_ptr_array_add(self->streams, conn);
	htmx_sse_connection_set_retry(conn, 3000);
	htmx_sse_connection_send_comment(conn, "lattice");
	/* a page whose stream was away missed what happened meanwhile */
	state = lattice_web_gate_state(self);
	htmx_sse_connection_send_event(conn, "gate", state, NULL);
	return htmx_response_new_streaming();
}

/* A timeline changed: tell the pages showing it. */
static void
on_timeline_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWebBackend *self;
	GHashTableIter iter;
	gpointer key;
	gpointer value;

	(void)position;
	(void)removed;
	(void)added;
	self = LATTICE_WEB_BACKEND(user_data);
	g_hash_table_iter_init(&iter, self->watched);
	while (g_hash_table_iter_next(&iter, &key, &value))
	{
		/* a thread's key is "ROOM\x1fROOT": the page refreshes by room */
		if (value == (gpointer)model)
		{
			const gchar *sep = strchr(key, '\x1f');
			g_autofree gchar *room = (sep != NULL) ? g_strndup(key, (gsize)(sep - (const gchar *)key)) : NULL;

			lattice_web_queue_push(self, room != NULL ? room : key);
		}
	}
}

static void
unwatch_one(
	gpointer data
){
	GObject *timeline;

	timeline = data;
	g_signal_handlers_disconnect_matched(timeline, G_SIGNAL_MATCH_FUNC, 0, 0, NULL,
	                                     (gpointer)on_timeline_changed, NULL);
	g_object_unref(timeline);
}

/*
 * lattice_web_watch_room:
 *
 * Follows @room_id's timeline once a page has shown it, so its changes
 * are pushed.  Watching is idempotent and ends with the run.
 */
void
lattice_web_watch_room(
	LatticeWebBackend *self,
	const gchar       *room_id
){
	LatticeTimelineModel *timeline;

	if (room_id == NULL || g_hash_table_contains(self->watched, room_id))
		return;
	timeline = lattice_app_get_timeline(self->app, room_id);
	if (timeline == NULL)
		return;
	g_signal_connect_after(timeline, "items-changed", G_CALLBACK(on_timeline_changed), self);
	g_hash_table_insert(self->watched, g_strdup(room_id), g_object_ref(timeline));
}

/*
 * lattice_web_watch_thread:
 *
 * Like lattice_web_watch_room() for a thread a page has shown: its
 * timeline's changes push a "timeline" event for @room_id, which the
 * open thread pane (same data-room) refreshes on.
 */
void
lattice_web_watch_thread(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *root_id
){
	LatticeTimelineModel *timeline;
	g_autofree gchar *key = NULL;

	if (room_id == NULL || root_id == NULL)
		return;
	key = g_strdup_printf("%s\x1f%s", room_id, root_id);
	if (g_hash_table_contains(self->watched, key))
		return;
	timeline = lattice_app_get_thread_timeline(self->app, room_id, root_id);
	if (timeline == NULL)
		return;
	g_signal_connect_after(timeline, "items-changed", G_CALLBACK(on_timeline_changed), self);
	g_hash_table_insert(self->watched, g_steal_pointer(&key), g_object_ref(timeline));
}

static void
on_rooms_items_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWebBackend *self;

	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	self = LATTICE_WEB_BACKEND(user_data);
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* Follows the active account's room list (LatticeApp::rooms-changed). */
static void
rebind_rooms(
	LatticeWebBackend *self
){
	LatticeRoomListModel *rooms;

	rooms = lattice_app_get_rooms(self->app);
	if (rooms != self->rooms)
	{
		if (self->rooms != NULL && self->rooms_changed_id != 0)
			g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
		self->rooms_changed_id = 0;
		g_set_object(&self->rooms, rooms);
		if (self->rooms != NULL)
			self->rooms_changed_id = g_signal_connect_after(self->rooms, "items-changed",
			                                                G_CALLBACK(on_rooms_items_changed), self);
		/* another account: its timelines are other objects, and what waited
		 * for a "send anyway" was the other's */
		g_hash_table_remove_all(self->watched);
		lattice_web_confirm_drop_all(self);
	}
	lattice_web_held_follow(self);
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

static void
on_app_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	rebind_rooms(LATTICE_WEB_BACKEND(user_data));
}

static void
on_app_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWebBackend *self;

	(void)object;
	self = LATTICE_WEB_BACKEND(user_data);
	if (g_strcmp0(g_param_spec_get_name(pspec), "theme") == 0)
		self->theme_dirty = TRUE;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* Anything about the account's encryption changed: the pane refreshes. */
static void
on_security_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)object;
	(void)pspec;
	/* the pane, and the sidebar's notice of a waiting request */
	self->security_dirty = TRUE;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

static void
on_devices_changed(
	LatticeSecurityCenter *security,
	const gchar           *user_id,
	gpointer               user_data
){
	on_security_changed(G_OBJECT(security), NULL, user_data);
}

/* lattice_web_verification_waits: somebody asked, and nobody answered yet. */
gboolean
lattice_web_verification_waits(
	LatticeWebBackend *self
){
	return self->verify != NULL && lattice_verification_session_get_incoming(self->verify) &&
	       lattice_verification_session_get_state(self->verify) == LATTICE_VERIFICATION_STATE_REQUESTED;
}

static void
on_verification_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	if (!lattice_web_verification_waits(LATTICE_WEB_BACKEND(user_data)))
		lattice_ios_notify_remove("verification");
	on_security_changed(object, pspec, user_data);
}

/*
 * lattice_web_set_verification:
 * @self: the backend
 * @session: (nullable): the verification the security pane shows
 *
 * Follows @session's state (the pane refreshes on every step) and drops
 * the previous one; while a request waits, the page has a popup, the
 * sidebar a notice, and iOS a notification when the app is not in front.
 */
void
lattice_web_set_verification(
	LatticeWebBackend          *self,
	LatticeVerificationSession *session
){
	if (self->verify == session)
		return;
	if (self->verify != NULL)
		g_signal_handlers_disconnect_by_data(self->verify, self);
	g_set_object(&self->verify, session);
	/* the buttons name the one they were drawn for */
	self->verify_n++;
	if (session != NULL)
		g_signal_connect(session, "notify::state", G_CALLBACK(on_verification_state), self);
	if (lattice_web_verification_waits(self))
		lattice_ios_notify_show("verification", "Verification request", "Open lattice to answer it.");
	else
		lattice_ios_notify_remove("verification");
	self->security_dirty = TRUE;
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/*
 * on_verification_requested:
 *
 * Someone asks to verify us: the security pane shows the request (with
 * Accept), and a popup over whatever is open leads there.  It takes no
 * focus, so nobody's typing is interrupted.  A verification
 * already under way keeps the pane, or emoji somebody is comparing would
 * turn into another person's; the new one waits until it is closed.
 */
static void
on_verification_requested(
	LatticeSecurityCenter      *security,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)security;
	if (self->verify != NULL && !lattice_verification_session_is_finished(self->verify) &&
	    !(lattice_verification_session_get_incoming(self->verify) &&
	      lattice_verification_session_get_state(self->verify) == LATTICE_VERIFICATION_STATE_REQUESTED))
	{
		on_security_changed(G_OBJECT(security), NULL, self);
		return;
	}
	lattice_web_set_verification(self, session);
}

/*
 * lattice_web_next_verification:
 *
 * The pane's verification is closed: shows the newest one that still
 * goes on, or none.
 */
void
lattice_web_next_verification(
	LatticeWebBackend *self
){
	GListModel *sessions = self->security != NULL ? lattice_security_center_get_sessions(self->security) : NULL;
	guint n;

	for (n = sessions != NULL ? g_list_model_get_n_items(sessions) : 0; n > 0; n--)
	{
		g_autoptr(LatticeVerificationSession) one = g_list_model_get_item(sessions, n - 1);

		if (one == self->verify || lattice_verification_session_is_finished(one))
			continue;
		lattice_web_set_verification(self, one);
		return;
	}
	lattice_web_set_verification(self, NULL);
}

/*
 * follow_security:
 *
 * Follows the active account's security center, so the status area's
 * "set up recovery" / "verify this session" notice appears as soon as
 * the library knows (after the first key query), not at the next sync.
 */
static void
follow_security(
	LatticeWebBackend *self
){
	LatticeSecurityCenter *security;

	security = (self->app != NULL) ? lattice_app_get_security(self->app) : NULL;
	if (security == self->security)
		return;
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	/* another account: its verification is not this one's */
	lattice_web_set_verification(self, NULL);
	if (security == NULL)
		return;
	self->security = g_object_ref(security);
	g_signal_connect(security, "notify::cross-signing", G_CALLBACK(on_app_notify), self);
	g_signal_connect(security, "notify::crypto-state", G_CALLBACK(on_app_notify), self);
	g_signal_connect(security, "notify", G_CALLBACK(on_security_changed), self);
	g_signal_connect(security, "devices-changed", G_CALLBACK(on_devices_changed), self);
	g_signal_connect(security, "verification-requested", G_CALLBACK(on_verification_requested), self);
}

static void
on_picture_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)object;
	(void)pspec;
	self->me_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/* Follows the active account's picture: the Account tab shows it. */
static void
follow_account(
	LatticeWebBackend *self
){
	LatticeAccount *account = (self->app != NULL) ? lattice_app_get_active_account(self->app) : NULL;

	if (account == self->account)
		return;
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_func(self->account, on_picture_changed, self);
	g_set_object(&self->account, account);
	if (account != NULL && !lattice_app_get_demo(self->app))
		lattice_ios_notify_prepare();
	if (account != NULL)
		g_signal_connect(account, "notify::avatar-mxc", G_CALLBACK(on_picture_changed), self);
	self->me_dirty = TRUE;
}

/* The active account changed: the list repaints, the notice follows. */
static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	follow_security(LATTICE_WEB_BACKEND(user_data));
	follow_account(LATTICE_WEB_BACKEND(user_data));
	on_app_notify(object, pspec, user_data);
}

/* ── sessions ────────────────────────────────────────────────────────── */

/*
 * The session id in @msg's Cookie header, if it names a live session.
 * Needs the headers only, so it works before a body is read.
 */
static gchar *
message_session(
	LatticeWebBackend *self,
	SoupServerMessage *msg
){
	const gchar *header;
	g_autoptr(GHashTable) cookies = NULL;
	const gchar *sid;
	gint64 *expires;

	header = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "Cookie");
	if (header == NULL || strlen(header) > 4096)
		return NULL;
	cookies = htmx_cookie_parse_request(header);
	if (cookies == NULL)
		return NULL;
	sid = g_hash_table_lookup(cookies, LATTICE_WEB_COOKIE);
	if (sid == NULL || strlen(sid) != LATTICE_WEB_TOKEN_BYTES * 2 || !htmx_session_exists(self->sessions, sid))
		return NULL;
	/* an expired session ends here */
	expires = g_hash_table_lookup(self->expiry, sid);
	if (expires == NULL || g_get_monotonic_time() > *expires)
	{
		htmx_session_destroy(self->sessions, sid);
		g_hash_table_remove(self->expiry, sid);
		return NULL;
	}
	return g_strdup(sid);
}

/* The session id of @request, if it names a live session. */
static gchar *
request_session(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	SoupServerMessage *msg = htmx_request_get_message(request);

	return msg != NULL ? message_session(self, msg) : NULL;
}

/* The Set-Cookie value for @sid (or, with %NULL, one that clears it). */
static gchar *
session_cookie(
	LatticeWebBackend *self,
	const gchar       *sid
){
	g_autoptr(HtmxCookie) cookie = NULL;

	cookie = htmx_cookie_new(LATTICE_WEB_COOKIE, sid != NULL ? sid : "");
	htmx_cookie_set_path(cookie, "/");
	htmx_cookie_set_http_only(cookie, TRUE);
	htmx_cookie_set_same_site(cookie, HTMX_COOKIE_SAME_SITE_STRICT);
	/* plain HTTP on loopback: a Secure cookie would never be sent back */
	htmx_cookie_set_secure(cookie, FALSE);
	htmx_cookie_set_max_age(cookie, sid != NULL ? self->session_seconds : 0);
	return htmx_cookie_to_set_cookie(cookie);
}

/*
 * lattice_web_request_sid:
 *
 * The session the request belongs to (free with g_free()), or %NULL.
 */
gchar *
lattice_web_request_sid(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	return request_session(self, request);
}

/*
 * lattice_web_request_csrf:
 *
 * The CSRF token of the request's session, for the page to send back
 * (hx-headers and the _csrf fields).  %NULL without a session.
 */
const gchar *
lattice_web_request_csrf(
	LatticeWebBackend *self,
	HtmxRequest       *request
){
	g_autofree gchar *sid = NULL;

	sid = request_session(self, request);
	if (sid == NULL)
		return NULL;
	return htmx_session_get_value(self->sessions, sid, "_csrf_token");
}

/*
 * start_session:
 *
 * The access token was right: a new session (its id and its CSRF token
 * from the kernel), and the cookie that names it.  Returns the answer:
 * a 303 to the page, so the token leaves the address bar at once.
 */
static HtmxResponse *
start_session(
	LatticeWebBackend *self
){
	HtmxResponse *response;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *cookie = NULL;
	gint64 *expires;

	sid = htmx_session_create(self->sessions);
	htmx_csrf_generate_token(self->csrf, sid);
	expires = g_new(gint64, 1);
	*expires = g_get_monotonic_time() + self->session_seconds * G_USEC_PER_SEC;
	g_hash_table_replace(self->expiry, g_strdup(sid), expires);
	cookie = session_cookie(self, sid);
	response = htmx_response_new_with_content("");
	htmx_response_set_status(response, 303);
	htmx_response_add_header(response, "Location", "/");
	htmx_response_append_header(response, "Set-Cookie", cookie);
	return response;
}

/* Whether @offered is this launch's access token (constant time). */
static gboolean
token_matches(
	LatticeWebBackend *self,
	const gchar       *offered
){
	if (offered == NULL || self->token == NULL || strlen(offered) != strlen(self->token))
		return FALSE;
	return htmx_secret_equals(self->token, offered);
}

/* GET /login?token=... (the link printed in the terminal) */
static HtmxResponse *
handle_login_get(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *response;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (token_matches(self, htmx_request_get_query_param(request, "token")))
		return start_session(self);
	response = lattice_web_html(lattice_web_render_token_page(
		htmx_request_get_query_param(request, "token") != NULL ? "That is not this session's access token." : NULL));
	htmx_response_set_status(response, 401);
	return response;
}

/* POST /login (the token form): the same, without the token in a URL. */
static HtmxResponse *
handle_login_post(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *response;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	if (token_matches(self, htmx_request_get_form_value(request, "token")))
		return start_session(self);
	response = lattice_web_html(lattice_web_render_token_page("That is not this session's access token."));
	htmx_response_set_status(response, 401);
	return response;
}

/* POST /logout: the session ends and its cookie is cleared. */
static HtmxResponse *
handle_logout(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	HtmxResponse *response;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *cookie = NULL;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	sid = request_session(self, request);
	if (sid != NULL)
	{
		htmx_session_destroy(self->sessions, sid);
		g_hash_table_remove(self->expiry, sid);
	}
	cookie = session_cookie(self, NULL);
	response = lattice_web_html(lattice_web_render_token_page(NULL));
	htmx_response_append_header(response, "Set-Cookie", cookie);
	if (htmx_request_is_htmx(request))
		htmx_response_redirect(response, "/");
	return response;
}

/* ── static files and the theme ──────────────────────────────────────── */

/* GET /static/<name>: the compiled-in stylesheet, script and htmx. */
static HtmxResponse *
handle_static(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	static const struct { const gchar *name; const gchar *type; } files[] = {
		{ "htmx.min.js", "text/javascript; charset=utf-8" },
		{ "lattice.js", "text/javascript; charset=utf-8" },
		{ "lattice.css", "text/css; charset=utf-8" },
	};
	const gchar *name;
	g_autofree gchar *path = NULL;
	g_autoptr(GBytes) bytes = NULL;
	HtmxResponse *response;
	guint i;

	(void)request;
	(void)user_data;
	name = (params != NULL) ? g_hash_table_lookup(params, "name") : NULL;
	/* a fixed list: nothing from the request reaches a path */
	for (i = 0; i < G_N_ELEMENTS(files); i++)
	{
		if (g_strcmp0(name, files[i].name) != 0)
			continue;
		path = g_strconcat(WEB_RESOURCE_PREFIX, files[i].name, NULL);
		bytes = g_resources_lookup_data(path, G_RESOURCE_LOOKUP_FLAGS_NONE, NULL);
		if (bytes == NULL)
			break;
		response = htmx_response_new();
		htmx_response_set_bytes(response, bytes);
		htmx_response_set_content_type(response, files[i].type);
		return response;
	}
	return plain_status(404, "not found");
}

/* GET /theme.css: the active theme's palette, from the library. */
static HtmxResponse *
handle_theme(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;
	LatticeConfig *config;
	g_autofree gchar *font = NULL;
	g_autofree gchar *mono = NULL;
	HtmxResponse *response;
	gchar *css;

	(void)request;
	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	config = lattice_app_get_config(self->app);
	font = lattice_config_get_string(config, "ui.font");
	mono = lattice_config_get_string(config, "ui.monospace_font");
	css = lattice_theme_get_web_css(lattice_app_get_theme(self->app), font, mono);
	{
		/* ui.tab_width, read by lattice.css's tab-size (an integer
		 * from the schema's 1..16, never text from elsewhere), and the
		 * library's rules for ui.code_style */
		g_autofree gchar *style = lattice_config_get_string(config, "ui.code_style");
		gchar *with_tabs = g_strdup_printf("%s\n:root { --lattice-tab-width: %d; }\n%s", css,
		                                   (gint)CLAMP(lattice_config_get_int(config, "ui.tab_width"), 1, 16),
		                                   lattice_code_style_get_web_css(lattice_code_style_from_string(style)));

		g_free(css);
		css = with_tabs;
	}
	response = htmx_response_new_with_content(css);
	htmx_response_set_content_type(response, "text/css; charset=utf-8");
	g_free(css);
	return response;
}

/* GET /: the whole page (or the token form, the gate pages). */
static HtmxResponse *
handle_page(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self;

	(void)params;
	self = LATTICE_WEB_BACKEND(user_data);
	return lattice_web_html(lattice_web_render_page(self, lattice_web_request_csrf(self, request),
	                                                lattice_web_valid_id(htmx_request_get_query_param(request, "room")),
	                                                htmx_request_get_query_param(request, "pane")));
}

/* ── the guard ───────────────────────────────────────────────────────── */

/*
 * lattice_web_upload_bound:
 *
 * The largest body POST /upload may have: web.max_upload_mb, or the
 * homeserver's m.upload.size when that is smaller, plus the multipart
 * framing.  Every other route keeps web.max_request_kb.
 */
gsize
lattice_web_upload_bound(
	LatticeWebBackend *self
){
	guint64 server = (self->app != NULL) ? lattice_app_get_upload_limit(self->app) : 0;
	guint64 bound = self->max_upload;

	if (server > 0 && server < bound)
		bound = server;
	return (gsize)MAX(bound + LATTICE_WEB_UPLOAD_SLACK, self->max_body);
}

/* The body limit of a request for @path. */
static gsize
body_limit(
	LatticeWebBackend *self,
	const gchar       *path
){
	return g_strcmp0(path, "/upload") == 0 || g_strcmp0(path, "/account/avatar") == 0 ? lattice_web_upload_bound(self) : self->max_body;
}

/* Headers every answer carries, set on the message before anything runs. */
static void
add_security_headers(
	SoupServerMessage *msg
){
	SoupMessageHeaders *headers;
	guint i;

	headers = soup_server_message_get_response_headers(msg);
	for (i = 0; i < G_N_ELEMENTS(security_headers); i++)
		soup_message_headers_replace(headers, security_headers[i][0], security_headers[i][1]);
}

/* Routes a browser may reach without a session. */
static gboolean
path_is_public(
	const gchar *path
){
	return g_strcmp0(path, "/login") == 0 || g_str_has_prefix(path, "/static/") ||
	       g_strcmp0(path, "/theme.css") == 0 || g_strcmp0(path, "/favicon.ico") == 0;
}

/*
 * origin_is_ours:
 *
 * A browser names the page that made a request in Origin (and, in
 * Sec-Fetch-Site, how it relates to us).  A POST from another site is
 * refused even before its CSRF token is looked at.  A client that sends
 * neither (curl, the tests) is judged on the token alone.
 */
static gboolean
origin_is_ours(
	LatticeWebBackend *self,
	SoupServerMessage *msg
){
	SoupMessageHeaders *headers;
	const gchar *origin;
	const gchar *site;
	g_autofree gchar *host_origin = NULL;
	const gchar *host;

	headers = soup_server_message_get_request_headers(msg);
	site = soup_message_headers_get_one(headers, "Sec-Fetch-Site");
	if (site != NULL && g_strcmp0(site, "same-origin") != 0 && g_strcmp0(site, "none") != 0)
		return FALSE;
	origin = soup_message_headers_get_one(headers, "Origin");
	if (origin == NULL)
		return TRUE;
	/* the Host already passed the check above: Origin must name it */
	host = soup_message_headers_get_one(headers, "Host");
	host_origin = g_strconcat("http://", host != NULL ? host : "", NULL);
	return g_strcmp0(origin, host_origin) == 0 || g_strcmp0(origin, self->origin) == 0;
}

/*
 * guard_middleware:
 *
 * The outermost middleware: headers, the Host check, the body size,
 * the session and CSRF, then the app lock's activity clock.
 */
static void
guard_middleware(
	HtmxContext        *context,
	HtmxMiddlewareNext  next,
	gpointer            next_data,
	gpointer            user_data
){
	LatticeWebBackend *self;
	HtmxRequest *request;
	SoupServerMessage *msg;
	const gchar *method;
	const gchar *path;
	const gchar *host;
	GBytes *body;
	g_autofree gchar *sid = NULL;
	gboolean safe;

	self = LATTICE_WEB_BACKEND(user_data);
	request = htmx_context_get_request(context);
	msg = htmx_request_get_message(request);
	if (msg == NULL)
	{
		htmx_context_set_response(context, plain_status(400, "bad request"));
		return;
	}
	add_security_headers(msg);
	method = soup_server_message_get_method(msg);
	path = htmx_request_get_path(request);

	/*
	 * The Host must name this listener.  On loopback that is this run's
	 * private name and nothing else (not 127.0.0.1, not localhost): the
	 * session cookie then belongs to a host no other port of this
	 * computer shares and nobody else can name.  It is the DNS-rebinding
	 * guard too.  Off loopback, the address the user confirmed.
	 */
	host = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "Host");
	if (self->host_name != NULL ? !lattice_net_host_is_name(host, self->host_name, self->port)
	                            : !lattice_net_host_is_allowed(host, self->listen, self->port))
	{
		htmx_context_set_response(context, plain_status(421, self->host_name != NULL
			? "unknown host: open the link lattice printed in its terminal"
			: "unknown host"));
		return;
	}

	/* the body size again, for anything got-headers could not see */
	body = htmx_request_get_body_bytes(request);
	if (body != NULL && g_bytes_get_size(body) > body_limit(self, path))
	{
		htmx_context_set_response(context, plain_status(413, "request too large"));
		return;
	}

	/* GET and HEAD only read; POST is the one method that changes anything */
	safe = g_strcmp0(method, "GET") == 0 || g_strcmp0(method, "HEAD") == 0;
	if (!safe && g_strcmp0(method, "POST") != 0)
	{
		htmx_context_set_response(context, plain_status(405, "method not allowed"));
		return;
	}
	if (!safe && !origin_is_ours(self, msg))
	{
		htmx_context_set_response(context, plain_status(403, "cross-site request refused"));
		return;
	}

	/* the session: everything but the token pages and static files */
	sid = request_session(self, request);
	if (sid == NULL && !path_is_public(path))
	{
		HtmxResponse *response;

		if (safe && g_strcmp0(path, "/") == 0)
			response = lattice_web_html(lattice_web_render_token_page(NULL));
		else
			response = plain_status(401, "sign in with the access token printed in the terminal");
		htmx_response_set_status(response, 401);
		if (htmx_request_is_htmx(request))
			htmx_response_redirect(response, "/");
		htmx_context_set_response(context, response);
		return;
	}
	if (sid != NULL)
	{
		const gchar *submitted;

		htmx_context_set_data(context, LATTICE_WEB_SESSION_KEY, g_strdup(sid), g_free);
		/* CSRF: every POST of a session carries the session's token */
		if (!safe && g_strcmp0(path, "/login") != 0)
		{
			g_autoptr(GHashTable) multipart = NULL;
			g_autoptr(GPtrArray) parts = NULL;

			submitted = soup_message_headers_get_one(soup_server_message_get_request_headers(msg), "X-CSRF-Token");
			if (submitted == NULL)
				submitted = htmx_request_get_form_value(request, "_csrf");
			/* an upload without script: the token is a multipart field */
			if (submitted == NULL && g_strcmp0(path, "/upload") == 0 && body != NULL &&
			    htmx_request_get_content_type(request) != NULL &&
			    g_str_has_prefix(htmx_request_get_content_type(request), "multipart/form-data"))
			{
				parts = htmx_uploaded_file_parse_multipart(htmx_request_get_content_type(request), body, &multipart,
				                                           NULL);
				if (multipart != NULL)
					submitted = g_hash_table_lookup(multipart, "_csrf");
			}
			if (!htmx_csrf_validate_token(self->csrf, sid, submitted))
			{
				htmx_context_set_response(context, plain_status(403, "CSRF token validation failed"));
				return;
			}
		}
		/* a request is activity for the app lock's idle clock */
		if (!safe && lattice_app_get_app_lock(self->app) != NULL)
		{
			LatticeAppLock *lock = lattice_app_get_app_lock(self->app);
			gboolean was_locked = lattice_app_lock_get_locked(lock);

			/* the page reports "read" by itself: nobody did anything, so
			 * a busy room must not keep the lock open */
			if (g_strcmp0(path, "/read") == 0)
				(void)lattice_app_lock_check_idle(lock, g_get_monotonic_time());
			else
				lattice_app_lock_report_activity(lock);
			/* the first request after a suspend may have closed it */
			if (!was_locked && lattice_app_lock_get_locked(lock))
			{
				self->rooms_dirty = TRUE;
				lattice_web_queue_push(self, NULL);
				htmx_context_set_response(context, plain_status(403, "lattice is locked"));
				return;
			}
		}
	}
	else if (!safe && g_strcmp0(path, "/login") != 0)
	{
		htmx_context_set_response(context, plain_status(401, "no session"));
		return;
	}
	next(context, next_data);
}

/*
 * A refused connection, taken from libsoup: the answer is written, then what
 * the client still sends is read into @buffer and thrown away for a short
 * time, because closing with unread data resets the connection and the
 * client would lose the answer.  Everything is asynchronous, and @timer
 * bounds the whole of it.  It holds nothing of the backend.
 */
typedef struct
{
	GIOStream    *stream;
	GSocket      *socket;
	GCancellable *cancellable;
	GSource      *timer;
	gchar        *answer;
	gsize         discarded;
	guint8        buffer[4096];
} Refusal;

static void
refusal_finish(
	Refusal *refusal
){
	g_source_destroy(refusal->timer);
	g_source_unref(refusal->timer);
	/* the stream is held by the operation until it is closed */
	g_io_stream_close_async(refusal->stream, G_PRIORITY_DEFAULT, NULL, NULL, NULL);
	g_object_unref(refusal->stream);
	g_object_unref(refusal->socket);
	g_object_unref(refusal->cancellable);
	g_free(refusal->answer);
	g_free(refusal);
}

/* Out of time: the pending write or read ends with CANCELLED. */
static gboolean
refusal_timed_out(
	gpointer user_data
){
	Refusal *refusal = user_data;

	g_cancellable_cancel(refusal->cancellable);
	return G_SOURCE_REMOVE;
}

static void refusal_discarded(GObject *source, GAsyncResult *result, gpointer user_data);

static void
refusal_drain(
	Refusal *refusal
){
	g_input_stream_read_async(g_io_stream_get_input_stream(refusal->stream), refusal->buffer,
	                          sizeof refusal->buffer, G_PRIORITY_DEFAULT, refusal->cancellable,
	                          refusal_discarded, refusal);
}

static void
refusal_discarded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Refusal *refusal = user_data;
	gssize got;

	got = g_input_stream_read_finish(G_INPUT_STREAM(source), result, NULL);
	refusal->discarded += got > 0 ? (gsize)got : 0;
	/* end of stream, an error, the time limit or enough */
	if (got <= 0 || refusal->discarded >= REFUSAL_LINGER_BYTES)
		refusal_finish(refusal);
	else
		refusal_drain(refusal);
}

static void
refusal_written(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Refusal *refusal = user_data;

	if (!g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, NULL, NULL))
	{
		refusal_finish(refusal);
		return;
	}
	/* the answer is out: say so, then drain what is in flight */
	g_socket_shutdown(refusal->socket, FALSE, TRUE, NULL);
	refusal_drain(refusal);
}

/*
 * refuse_request:
 *
 * Answers @msg with @status (@reason its phrase, @text, a literal, its
 * body) and stops its body being read.  A status alone does not
 * do that: libsoup still reads and keeps the whole body and only skips the
 * handler.  Called from got-headers or got-chunk, where libsoup allows the
 * connection to be taken (its I/O touches nothing of the message after
 * either signal).
 */
static void
refuse_request(
	SoupServerMessage *msg,
	guint              status,
	const gchar       *reason,
	const gchar       *text
){
	SoupMessageBody *body;
	g_autoptr(GSocket) socket = NULL;
	GIOStream *stream = NULL;
	Refusal *refusal;
	GString *answer;
	guint i;

	/* nothing more is kept, and what was read may hold a secret */
	body = soup_server_message_get_request_body(msg);
	soup_message_body_set_accumulate(body, FALSE);
	htmx_secret_wipe_message_body(body);

	/* lattice listens for HTTP/1 only (no TLS); a multiplexed connection
	 * could not be taken for one stream */
	if (soup_server_message_get_http_version(msg) < SOUP_HTTP_2_0)
	{
		socket = soup_server_message_get_socket(msg);
		if (socket != NULL)
			g_object_ref(socket);
		if (socket != NULL)
			stream = soup_server_message_steal_connection(msg);
	}
	if (stream == NULL)
	{
		add_security_headers(msg);
		soup_message_headers_replace(soup_server_message_get_response_headers(msg), "Connection", "close");
		soup_server_message_set_status(msg, status, NULL);
		soup_server_message_set_response(msg, "text/plain; charset=utf-8", SOUP_MEMORY_STATIC,
		                                 text, strlen(text));
		return;
	}

	answer = g_string_new(NULL);
	g_string_printf(answer, "HTTP/1.1 %u %s\r\n"
	                "Content-Type: text/plain; charset=utf-8\r\n"
	                "Content-Length: %" G_GSIZE_FORMAT "\r\n"
	                "Connection: close\r\n",
	                status, reason, strlen(text));
	for (i = 0; i < G_N_ELEMENTS(security_headers); i++)
		g_string_append_printf(answer, "%s: %s\r\n", security_headers[i][0], security_headers[i][1]);
	g_string_append_printf(answer, "\r\n%s", text);

	refusal = g_new0(Refusal, 1);
	refusal->stream = stream;
	refusal->socket = g_steal_pointer(&socket);
	refusal->cancellable = g_cancellable_new();
	refusal->answer = g_string_free(answer, FALSE);
	refusal->timer = g_timeout_source_new_seconds(REFUSAL_LINGER_SECONDS);
	g_source_set_callback(refusal->timer, refusal_timed_out, refusal, NULL);
	g_source_attach(refusal->timer, g_main_context_get_thread_default());
	g_output_stream_write_all_async(g_io_stream_get_output_stream(refusal->stream), refusal->answer,
	                                strlen(refusal->answer), G_PRIORITY_DEFAULT, refusal->cancellable,
	                                refusal_written, refusal);
}

/* The body limit of @msg's route. */
static gsize
message_limit(
	LatticeWebBackend *self,
	SoupServerMessage *msg
){
	GUri *uri = soup_server_message_get_uri(msg);

	return body_limit(self, uri != NULL ? g_uri_get_path(uri) : NULL);
}

/*
 * on_got_headers:
 *
 * Before a body is read, and before anybody is asked who they are: a
 * declared length over the route's limit (POST /upload:
 * lattice_web_upload_bound(); everything else: web.max_request_kb), or a
 * chunked body (no browser form uses one), is refused (413) and not read.
 * A body within that but over web.max_request_kb, which only /upload
 * takes, is read only for a session (else 401).  The CSRF token is not
 * looked at here: an upload without script carries it in the body, so
 * the guard checks it.
 */
static void
on_got_headers(
	SoupServerMessage *msg,
	gpointer           user_data
){
	LatticeWebBackend *self;
	SoupMessageHeaders *headers;
	goffset length;

	self = LATTICE_WEB_BACKEND(user_data);
	headers = soup_server_message_get_request_headers(msg);
	length = soup_message_headers_get_encoding(headers) == SOUP_ENCODING_CONTENT_LENGTH
		? soup_message_headers_get_content_length(headers) : 0;
	/*
	 * Over htmx-glib's cap, which a negative length is as unsigned: its
	 * handler ran first and has the connection, whatever status the message
	 * already had (htmx-glib 1.3.0 or later).  Taking it again would drop
	 * its reference twice.
	 */
	if ((guint64)length > self->body_cap)
		return;
	if (soup_message_headers_get_encoding(headers) == SOUP_ENCODING_CHUNKED ||
	    (length > 0 && (guint64)length > message_limit(self, msg)))
		refuse_request(msg, 413, "Content Too Large", "request too large");
	else if (length > 0 && (guint64)length > self->max_body)
	{
		g_autofree gchar *sid = message_session(self, msg);

		if (sid == NULL)
			refuse_request(msg, 401, "Unauthorized", "no session");
	}
}

/*
 * on_got_chunk:
 *
 * No more than the route's limit is ever kept.  HTTP/1 framing already
 * holds a body to its declared length, so this is for a body whose length
 * is not what was declared.
 */
static void
on_got_chunk(
	SoupServerMessage *msg,
	GBytes            *chunk,
	gpointer           user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	SoupMessageBody *body = soup_server_message_get_request_body(msg);

	(void)chunk;
	if (soup_server_message_get_status(msg) == 0 && body->length > 0 &&
	    (guint64)body->length > message_limit(self, msg) && (guint64)body->length <= self->body_cap)
		refuse_request(msg, 413, "Content Too Large", "request too large");
}

static void
on_request_started(
	SoupServer        *server,
	SoupServerMessage *msg,
	gpointer           user_data
){
	(void)server;
	g_signal_connect(msg, "got-headers", G_CALLBACK(on_got_headers), user_data);
	g_signal_connect(msg, "got-chunk", G_CALLBACK(on_got_chunk), user_data);
}

/* ── the app lock's idle clock ───────────────────────────────────────── */

static gboolean
check_idle(
	gpointer user_data
){
	LatticeWebBackend *self;
	LatticeAppLock *lock;

	self = LATTICE_WEB_BACKEND(user_data);
	lock = lattice_app_get_app_lock(self->app);
	if (lock != NULL && lattice_app_lock_check_idle(lock, g_get_monotonic_time()))
	{
		self->rooms_dirty = TRUE;
		lattice_web_queue_push(self, NULL);
	}
	return G_SOURCE_CONTINUE;
}

/* ── LatticeBackend ──────────────────────────────────────────────────── */

static const gchar *
web_get_name(
	LatticeBackend *backend
){
	(void)backend;
	return "web";
}

static const gchar * const *
web_get_aliases(
	LatticeBackend *backend
){
	static const gchar * const aliases[] = { "htmx", NULL };

	(void)backend;
	return aliases;
}

static const gchar *
web_get_description(
	LatticeBackend *backend
){
	(void)backend;
	return "browser frontend (HTMX on a local port)";
}

/* Never the fallback for a missing display: it opens a port. */
static gboolean
web_get_explicit_only(
	LatticeBackend *backend
){
	(void)backend;
	return TRUE;
}

/*
 * confirm_remote:
 *
 * web.listen is not loopback: the interface would be on the network over
 * plain HTTP.  Asked on the terminal at every start; no terminal, no
 * answer or anything but "yes" refuses.
 */
static gboolean
confirm_remote(
	const gchar *listen
){
	gchar answer[16];

	g_printerr("lattice: web.listen is %s, which is not a loopback address.\n"
	           "lattice: the web frontend would be reachable from the network over plain HTTP:\n"
	           "lattice: the access token, the session cookie and every message travel unencrypted.\n",
	           listen);
	if (!isatty(STDIN_FILENO))
	{
		g_printerr("lattice: refusing without confirmation (stdin is not a terminal); set web.listen to 127.0.0.1\n");
		return FALSE;
	}
	g_printerr("lattice: type \"yes\" to listen there anyway: ");
	if (fgets(answer, sizeof answer, stdin) == NULL)
		return FALSE;
	g_strstrip(answer);
	return g_strcmp0(answer, "yes") == 0;
}

/* The port soup bound (web.port may be 0: the system chose one). */
static guint
bound_port(
	HtmxServer *server
){
	GSList *uris;
	GSList *l;
	guint port;

	port = 0;
	uris = htmx_server_get_listen_uris(server);
	for (l = uris; l != NULL && port == 0; l = l->next)
	{
		g_autoptr(GUri) uri = g_uri_parse(l->data, G_URI_FLAGS_NONE, NULL);

		if (uri != NULL && g_uri_get_port(uri) > 0)
			port = (guint)g_uri_get_port(uri);
	}
	g_slist_free_full(uris, g_free);
	return port;
}

static gboolean
on_quit_signal(
	gpointer user_data
){
	LatticeWebBackend *self;

	self = LATTICE_WEB_BACKEND(user_data);
	if (self->loop != NULL)
		g_main_loop_quit(self->loop);
	return G_SOURCE_CONTINUE;
}

/* Every route; the guard runs in front of all of them. */
static void
register_routes(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_get(router, "/", handle_page, self);
	htmx_router_get(router, "/login", handle_login_get, self);
	htmx_router_post(router, "/login", handle_login_post, self);
	htmx_router_post(router, "/logout", handle_logout, self);
	htmx_router_get(router, "/static/:name", handle_static, self);
	htmx_router_get(router, "/theme.css", handle_theme, self);
	htmx_router_get(router, "/events", handle_events, self);
	htmx_router_get(router, "/gate", handle_gate, self);
	lattice_web_routes_register(self, router);
}

/* Closes what run() opened; safe to call on every exit path. */
static void
web_shutdown(
	LatticeWebBackend *self
){
	GSList *l;

	if (self->push_id != 0)
		g_source_remove(self->push_id);
	self->push_id = 0;
	if (self->idle_id != 0)
		g_source_remove(self->idle_id);
	self->idle_id = 0;
	if (self->app != NULL)
		lattice_web_accounts_stop(self);
	lattice_web_widgets_hide(self);
	lattice_web_ai_stop(self);
	if (self->ai_delta_id != 0 && self->app != NULL)
		g_signal_handler_disconnect(lattice_app_get_ai(self->app), self->ai_delta_id);
	self->ai_delta_id = 0;
	g_clear_pointer(&self->ai_pending, lattice_ai_request_unref);
	g_clear_pointer(&self->ai_confirm, lattice_ai_confirmation_unref);
	if (self->quick_cancel != NULL)
		g_cancellable_cancel(self->quick_cancel);
	g_clear_object(&self->quick_cancel);
	if (self->query != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->query, self);
		lattice_query_pane_cancel(self->query);
	}
	g_clear_object(&self->query);
	if (self->commands != NULL)
		g_signal_handlers_disconnect_by_data(self->commands, self);
	g_clear_object(&self->commands);
	/* a file that waited for "send anyway" is wiped with the others */
	lattice_web_confirm_drop_all(self);
	lattice_web_actions_stop(self);
	while (self->streams->len > 0)
	{
		HtmxSseConnection *conn = g_ptr_array_index(self->streams, self->streams->len - 1);

		g_signal_handlers_disconnect_by_data(conn, self);
		htmx_sse_connection_close(conn);
		g_ptr_array_remove_index(self->streams, self->streams->len - 1);
	}
	if (self->server != NULL)
		htmx_server_stop(self->server);
	g_clear_object(&self->server);
	for (l = self->app_handlers; l != NULL && self->app != NULL; l = l->next)
		g_signal_handler_disconnect(self->app, (gulong)GPOINTER_TO_SIZE(l->data));
	lattice_web_picker_stop(self);
	g_clear_pointer(&self->app_handlers, g_slist_free);
	if (self->held != NULL)
		g_signal_handlers_disconnect_by_data(self->held, self);
	g_clear_object(&self->held);
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_data(self->account, self);
	g_clear_object(&self->account);
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	if (self->verify != NULL)
		g_signal_handlers_disconnect_by_data(self->verify, self);
	g_clear_object(&self->verify);
	if (self->rooms != NULL && self->rooms_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	self->rooms_changed_id = 0;
	g_clear_object(&self->rooms);
	g_hash_table_remove_all(self->watched);
	g_hash_table_remove_all(self->dirty);
	g_hash_table_remove_all(self->expiry);
	g_clear_object(&self->csrf);
	g_clear_object(&self->sessions);
	if (self->token != NULL)
		htmx_secret_free(g_steal_pointer(&self->token));
	g_clear_pointer(&self->loop, g_main_loop_unref);
	self->app = NULL;
}

static gint
web_run(
	LatticeBackend  *backend,
	LatticeApp      *app,
	gint             argc,
	gchar          **argv
){
	LatticeWebBackend *self;
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *bind = NULL;
	g_autoptr(HtmxConfig) server_config = NULL;
	gint64 port;
	guint int_id;
	guint term_id;

	(void)argc;
	(void)argv;
	self = LATTICE_WEB_BACKEND(backend);
	self->app = app;
	config = lattice_app_get_config(app);

	/* where to listen: loopback, or a confirmed network address */
	g_free(self->listen);
	self->listen = lattice_config_get_string(config, "web.listen");
	if (self->listen == NULL || (!lattice_net_address_is_loopback(self->listen) &&
	                             !lattice_net_address_is_wildcard(self->listen) &&
	                             !g_hostname_is_ip_address(self->listen)))
	{
		g_printerr("lattice: web.listen must be an IP address or localhost\n");
		self->app = NULL;
		return 1;
	}
	if (!lattice_net_address_is_loopback(self->listen) && !confirm_remote(self->listen))
	{
		self->app = NULL;
		return 1;
	}
	port = lattice_config_get_int(config, "web.port");
	self->max_body = (gsize)lattice_config_get_int(config, "web.max_request_kb") * 1024;
	self->max_upload = (gsize)lattice_config_get_int(config, "web.max_upload_mb") * 1024 * 1024;
	self->session_seconds = lattice_config_get_int(config, "web.session_hours") * 3600;

	/* the per-launch access token and the session store */
	self->token = htmx_secret_new_hex(LATTICE_WEB_TOKEN_BYTES);
	self->sessions = htmx_session_new();
	self->csrf = htmx_csrf_new(self->sessions);
	self->loop = g_main_loop_new(NULL, FALSE);

	/*
	 * The server: the guard in front of every route, the size check before
	 * every body.  htmx-glib's cap is the second net: the largest body any
	 * route takes.  The settings it comes from are read here only.
	 */
	self->body_cap = MAX(self->max_upload + LATTICE_WEB_UPLOAD_SLACK, self->max_body);
	server_config = htmx_config_new();
	htmx_config_set_max_body_size(server_config, self->body_cap);
	self->server = htmx_server_new_with_config(server_config);
	htmx_server_use(self->server, guard_middleware, self, NULL);
	register_routes(self, htmx_server_get_router(self->server));
	g_signal_connect(htmx_server_get_soup_server(self->server), "request-started",
	                 G_CALLBACK(on_request_started), self);
	bind = g_strdup(g_strcmp0(self->listen, "localhost") == 0 ? "127.0.0.1" : self->listen);
	if (!htmx_server_listen_on(self->server, bind, (guint16)port, &error))
	{
		g_printerr("lattice: web: cannot listen on %s:%" G_GINT64_FORMAT ": %s\n", self->listen, port,
		           error->message);
		web_shutdown(self);
		return 1;
	}
	self->port = bound_port(self->server);
	g_free(self->origin);
	g_clear_pointer(&self->host_name, g_free);
	if (lattice_net_address_is_loopback(self->listen))
	{
		/* a name of this run's own: see lattice_net_new_private_host() */
		self->host_name = lattice_net_new_private_host(&error);
		if (self->host_name == NULL)
		{
			g_printerr("lattice: web: no random bytes for the address: %s\n", error->message);
			web_shutdown(self);
			return 1;
		}
		self->origin = g_strdup_printf("http://%s:%u", self->host_name, self->port);
	}
	else
		self->origin = lattice_net_format_origin(self->listen, self->port);

	/* the library's side: plugins, the room list, accounts */
	lattice_plugin_manager_load_all_async(lattice_app_get_plugins(app), NULL, NULL, NULL);
	lattice_app_preload(app);
	rebind_rooms(self);
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect(app, "rooms-changed", G_CALLBACK(on_app_rooms_changed), self)));
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect(app, "notify::theme", G_CALLBACK(on_app_notify), self)));
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect(app, "notify::sync-state", G_CALLBACK(on_app_notify), self)));
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect(app, "notify::sync-status", G_CALLBACK(on_app_notify), self)));
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect(app, "notify::active-account", G_CALLBACK(on_active_account), self)));
	self->app_handlers = g_slist_prepend(self->app_handlers, GSIZE_TO_POINTER(
		g_signal_connect_swapped(app, "plugin-media-picker", G_CALLBACK(lattice_web_picker_show), self)));
	follow_security(self);
	follow_account(self);
	/* tests and captures of the demo only: Alice asks to verify us */
	if (self->security != NULL && lattice_app_get_demo(self->app) &&
	    g_strcmp0(g_getenv("LATTICE_WEB_VERIFY_REQUEST"), "1") == 0)
		lattice_security_center_demo_request(self->security, "@alice:lattice.demo", "ALICEPHONE");
	/* tests and captures of the demo only: the demo's media picker, open */
	if (lattice_app_get_demo(self->app) && g_strcmp0(g_getenv("LATTICE_WEB_DEMO_PICKER"), "1") == 0)
		lattice_app_open_demo_media_picker(self->app, LATTICE_DEMO_ROOM_ID);
	else if (lattice_app_get_demo(self->app) && g_strcmp0(g_getenv("LATTICE_WEB_DEMO_PICKER"), "cards") == 0)
		lattice_app_open_demo_choices(self->app, LATTICE_DEMO_ROOM_ID);
	lattice_web_accounts_start(self);
	self->idle_id = g_timeout_add_seconds(5, check_idle, self);

	/* the address and the token go to the terminal, nowhere else */
	g_print("lattice: web frontend listening on %s/\n", self->origin);
	g_print("lattice: open %s/login?token=%s\n", self->origin, self->token);
	g_print("lattice: (the token is new at every start; press Ctrl+C to stop)\n");
	fflush(stdout);

	int_id = g_unix_signal_add(SIGINT, on_quit_signal, self);
	term_id = g_unix_signal_add(SIGTERM, on_quit_signal, self);
	g_main_loop_run(self->loop);
	g_source_remove(int_id);
	g_source_remove(term_id);
	web_shutdown(self);
	return 0;
}

static void
lattice_web_backend_finalize(
	GObject *object
){
	LatticeWebBackend *self;

	self = LATTICE_WEB_BACKEND(object);
	if (self->token != NULL)
		htmx_secret_free(self->token);
	g_ptr_array_unref(self->streams);
	g_hash_table_unref(self->watched);
	g_hash_table_unref(self->dirty);
	g_hash_table_unref(self->expiry);
	g_free(self->listen);
	g_free(self->host_name);
	g_free(self->origin);
	g_free(self->status);
	g_free(self->pass_title);
	g_free(self->pass_description);
	g_free(self->pass_error);
	g_free(self->gate_state);
	g_clear_pointer(&self->confirms, g_ptr_array_unref);
	g_clear_object(&self->held);
	g_free(self->signin_error);
	g_free(self->signin_server);
	g_free(self->signin_user);
	if (self->signin_password != NULL)
		lattice_secret_free(self->signin_password);
	g_clear_object(&self->signin_hs);
	g_clear_object(&self->signin_qr);
	g_free(self->signin_idp);
	g_free(self->signin_uri);
	g_free(self->unlock_error);
	g_clear_pointer(&self->shown, g_ptr_array_unref);
	g_hash_table_unref(self->pins);
	g_ptr_array_unref(self->upload_dirs);
	if (self->ai_text != NULL)
		g_string_free(self->ai_text, TRUE);
	g_free(self->ai_title);
	g_free(self->ai_room);
	g_free(self->ai_notice);
	g_free(self->ai_source);
	g_free(self->ai_lql);
	g_free(self->focus_event);
	G_OBJECT_CLASS(lattice_web_backend_parent_class)->finalize(object);
}

static void
lattice_web_backend_class_init(
	LatticeWebBackendClass *klass
){
	LatticeBackendClass *backend_class;

	G_OBJECT_CLASS(klass)->finalize = lattice_web_backend_finalize;
	backend_class = LATTICE_BACKEND_CLASS(klass);
	backend_class->get_name = web_get_name;
	backend_class->get_aliases = web_get_aliases;
	backend_class->get_description = web_get_description;
	backend_class->run = web_run;
	backend_class->get_explicit_only = web_get_explicit_only;
}

static void
lattice_web_backend_init(
	LatticeWebBackend *self
){
	self->streams = g_ptr_array_new_with_free_func(g_object_unref);
	self->watched = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, unwatch_one);
	self->dirty = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->expiry = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->max_body = 64 * 1024;
	self->max_upload = 100 * 1024 * 1024;
	self->session_seconds = 12 * 3600;
	self->pins = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->upload_dirs = g_ptr_array_new_with_free_func(g_free);
	self->confirms = lattice_web_confirm_new_list();
}

/**
 * lattice_web_backend_new:
 *
 * Returns: (transfer full): the browser frontend
 */
LatticeBackend *
lattice_web_backend_new(void)
{
	return g_object_new(LATTICE_TYPE_WEB_BACKEND, NULL);
}
