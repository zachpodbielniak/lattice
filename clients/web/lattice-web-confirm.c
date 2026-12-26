/* lattice-web-confirm.c - "send anyway", held messages, a changed identity
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * What the library asks the user before it goes on:
 *
 *   - The unverified-session gate (LATTICE_ERROR_NEEDS_CONFIRMATION): the
 *     page shows the library's message and "Send anyway".  What was
 *     refused stays here, on the server, under a random number only that
 *     button carries.  The button sends exactly that, in the room and
 *     thread it was refused in, for the browser session that asked, once;
 *     the number is worth nothing after its first use, after ten minutes,
 *     when the room's unverified sessions are others, when the account
 *     changes or when the app lock closes.  A page cannot name what is
 *     sent, so neither can a page that got hold of the CSRF token.
 *   - Messages an earlier run did not send (docs/frontends/held-messages.org):
 *     a list with Send and Discard for each room, and the same two on the
 *     message's own row.
 *   - A new identity of somebody (their encryption was reset): "I
 *     understand" accepts it.  Verifying them stays with the desktop and
 *     terminal apps.
 */

#include "lattice-web-private.h"

#include <string.h>

/* questions kept at once, how long one may be answered, bytes of its number */
#define CONFIRMS_MAX      (8)
#define CONFIRM_LIFE_USEC (10 * 60 * G_USEC_PER_SEC)
#define CONFIRM_BYTES     (16)

struct _LatticeWebConfirm
{
	LatticeWebBackend     *self;         /* not a reference: it owns us */
	gchar                 *nonce;
	gchar                 *sid;          /* the browser session that was asked */
	gchar                 *room_id;
	gchar                 *thread;       /* or NULL */
	gchar                 *mode;         /* what the composer was replying to or editing */
	gchar                 *from;         /* "composer", "upload" or "page": what the button swaps */
	LatticeChatController *controller;   /* ref: who refused */
	gchar                 *sessions;     /* the unverified ones the question names */
	gulong                 changed_id;
	gint64                 made_at;      /* monotonic µs */
	LatticeWebSendAgain    again;
	gpointer               data;
	GDestroyNotify         destroy;
};

/* the messages the composer replies to and edits, as one string */
static gchar *
composer_mode(
	LatticeChatController *controller
){
	const gchar *reply = lattice_chat_controller_get_reply_to(controller);
	const gchar *edit = lattice_chat_controller_get_editing(controller);

	return g_strdup_printf("%s\n%s", reply != NULL ? reply : "", edit != NULL ? edit : "");
}

static void
confirm_free(
	gpointer data
){
	LatticeWebConfirm *c = data;

	g_clear_signal_handler(&c->changed_id, c->controller);
	if (c->data != NULL && c->destroy != NULL)
		c->destroy(c->data);
	g_object_unref(c->controller);
	g_free(c->nonce);
	g_free(c->sid);
	g_free(c->room_id);
	g_free(c->thread);
	g_free(c->mode);
	g_free(c->from);
	g_free(c->sessions);
	g_free(c);
}

/* The room's unverified sessions are others: nobody agreed to these. */
static void
on_unverified_changed(
	GObject    *controller,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeWebConfirm *c = user_data;

	(void)controller;
	(void)pspec;
	g_ptr_array_remove(c->self->confirms, c);
}

/**
 * lattice_web_confirm_agree:
 * @self: the backend
 * @room_id: the room
 * @thread: (nullable): the thread
 *
 * The user agreed to send to the room's unverified sessions, and what
 * they agreed to goes out next.  Only the sessions the question named: with
 * others in the room by now, that is refused and asks anew.
 */
void
lattice_web_confirm_agree(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *thread
){
	LatticeChatController *controller = lattice_web_controller_for(self, room_id, thread);

	if (controller != NULL)
		(void)lattice_chat_controller_accept_unverified_seen(controller, self->agreed);
}

/**
 * lattice_web_confirm_drop_all:
 * @self: the backend
 *
 * Forgets every open question and what it would send (the account or the
 * app lock changed, or the frontend ends).
 */
void
lattice_web_confirm_drop_all(
	LatticeWebBackend *self
){
	if (self->confirms != NULL)
		g_ptr_array_set_size(self->confirms, 0);
}

/**
 * lattice_web_confirm_ask:
 * @self: the backend
 * @sid: (nullable): the browser session of the request
 * @room_id: the room
 * @thread: (nullable): the thread
 * @from: what the button's answer replaces: "composer", "upload" or "page"
 * @error: the library's refusal
 * @again: sends what was refused, once more
 * @data: (transfer full) (nullable): what @again sends
 * @destroy: (nullable): frees @data
 *
 * When @error is the unverified-session gate's: keeps @data and gives the
 * question with its "Send anyway" button.  Any other error (or a refusal
 * that is not this question) gives %NULL and frees @data.
 *
 * Returns: (transfer full) (nullable): the question's HTML
 */
gchar *
lattice_web_confirm_ask(
	LatticeWebBackend   *self,
	const gchar         *sid,
	const gchar         *room_id,
	const gchar         *thread,
	const gchar         *from,
	const GError        *error,
	LatticeWebSendAgain  again,
	gpointer             data,
	GDestroyNotify       destroy
){
	LatticeChatController *controller = lattice_web_controller_for(self, room_id, thread);
	LatticeWebConfirm *c;
	HtmxDiv *card;
	g_autofree gchar *vals = NULL;
	const gchar *target;
	const gchar *text = NULL;

	if (sid != NULL && controller != NULL &&
	    g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		/* held messages are refused without their controller being asked */
		if (lattice_chat_controller_get_unverified(controller) == NULL)
			g_signal_emit_by_name(controller, "check-trust");
		text = lattice_chat_controller_get_unverified(controller);
	}
	if (text == NULL)
	{
		if (data != NULL && destroy != NULL)
			destroy(data);
		return NULL;
	}
	while (self->confirms->len >= CONFIRMS_MAX)
		g_ptr_array_remove_index(self->confirms, 0);
	c = g_new0(LatticeWebConfirm, 1);
	c->self = self;
	c->nonce = htmx_secret_new_hex(CONFIRM_BYTES);
	c->sid = g_strdup(sid);
	c->room_id = g_strdup(room_id);
	c->thread = g_strdup(thread);
	c->mode = composer_mode(controller);
	c->from = g_strdup(from);
	c->controller = g_object_ref(controller);
	c->sessions = g_strdup(lattice_chat_controller_get_unverified_key(controller));
	c->made_at = g_get_monotonic_time();
	c->again = again;
	c->data = data;
	c->destroy = destroy;
	c->changed_id = g_signal_connect(controller, "notify::unverified", G_CALLBACK(on_unverified_changed), c);
	g_ptr_array_add(self->confirms, c);

	card = htmx_div_new();
	lattice_web_dress(card, "send-confirm", NULL);
	htmx_element_set_attribute(HTMX_ELEMENT(card), "role", "alert");
	lattice_web_adopt(card, lattice_web_span("warning", text));
	vals = lattice_web_vals("room", room_id, "thread", thread, "nonce", c->nonce, "from", from, NULL);
	target = g_strcmp0(from, "composer") == 0 ? "#composer" : g_strcmp0(from, "upload") == 0 ? "#upload-notice" : "#chat";
	lattice_web_adopt(card, lattice_web_action_button("Send anyway", "destructive", "/send/anyway", vals, target, NULL));
	{
		g_autofree gchar *href = lattice_web_url_with("/", "room", room_id);
		g_autofree gchar *who = lattice_web_url_with("/room-settings", "room", room_id);

		lattice_web_adopt(card, lattice_web_pane_link(href, who, "header-link", "Who is it?"));
	}
	return lattice_web_finish(card);
}

/* The answer to a button whose question is not open any more. */
static HtmxResponse *
out_of_date(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread
){
	static const gchar text[] = "Nothing was sent: the question is out of date. Send it again to be asked anew.";
	const gchar *from = lattice_web_param(request, "from");
	const gchar *body = lattice_web_param(request, "body");

	if (body != NULL && (strlen(body) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(body, -1, NULL)))
		body = NULL;
	if (g_strcmp0(from, "composer") == 0)
		return lattice_web_composer_and_timeline(self, room_id, thread, body, text);
	if (g_strcmp0(from, "upload") == 0)
		return lattice_web_upload_answer(self, room_id, thread, text, NULL);
	return lattice_web_html(lattice_web_render_chat(self, room_id, thread, body, text));
}

/*
 * handle_send_anyway:
 *
 * POST /send/anyway (nonce, room, thread, from): the user agreed to send
 * what the question was about.  The question is taken before anything
 * else is looked at, so its number works once whatever comes of it.
 */
static HtmxResponse *
handle_send_anyway(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	HtmxResponse *gate;
	HtmxResponse *response;
	LatticeWebConfirm *c = NULL;
	const gchar *room_id;
	const gchar *thread;
	const gchar *nonce;
	g_autofree gchar *sid = NULL;
	g_autofree gchar *mode = NULL;
	guint i;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	thread = lattice_web_request_thread(self, request, room_id);
	nonce = lattice_web_param(request, "nonce");
	sid = lattice_web_request_sid(self, request);
	if (room_id == NULL || nonce == NULL || sid == NULL)
		return lattice_web_not_found();
	for (i = 0; i < self->confirms->len && c == NULL; i++)
	{
		LatticeWebConfirm *one = g_ptr_array_index(self->confirms, i);

		if (htmx_secret_equals(one->nonce, nonce))
			c = g_ptr_array_steal_index(self->confirms, i);
	}
	if (c == NULL)
		return out_of_date(self, request, room_id, thread);
	mode = composer_mode(c->controller);
	/* the same browser session, room, thread, account and reply */
	if (g_strcmp0(c->sid, sid) != 0 || g_strcmp0(c->room_id, room_id) != 0 || g_strcmp0(c->thread, thread) != 0 ||
	    lattice_web_controller_for(self, room_id, thread) != c->controller ||
	    g_get_monotonic_time() - c->made_at > CONFIRM_LIFE_USEC ||
	    (g_strcmp0(c->from, "page") != 0 && g_strcmp0(c->mode, mode) != 0))
	{
		confirm_free(c);
		return out_of_date(self, request, room_id, thread);
	}
	g_clear_signal_handler(&c->changed_id, c->controller);
	self->agreed = c->sessions;
	response = c->again(self, request, room_id, thread, sid, TRUE, c->data);
	self->agreed = NULL;
	confirm_free(c);
	return response;
}

/* ── messages an earlier run did not send ────────────────────────────── */

/* The rooms with held messages of the active account, or NULL (demo). */
static GListModel *
held_rooms(
	LatticeWebBackend *self
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);

	return account != NULL ? lattice_account_get_held_rooms(account) : NULL;
}

static void
on_held_changed(
	GListModel *rooms,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);

	(void)rooms;
	(void)position;
	(void)removed;
	(void)added;
	/* the sidebar's notice */
	self->rooms_dirty = TRUE;
	lattice_web_queue_push(self, NULL);
}

/**
 * lattice_web_held_follow:
 * @self: the backend
 *
 * Follows the active account's held messages, for the sidebar's notice.
 */
void
lattice_web_held_follow(
	LatticeWebBackend *self
){
	GListModel *rooms = self->app != NULL ? held_rooms(self) : NULL;

	if (rooms == self->held)
		return;
	if (self->held != NULL)
		g_signal_handlers_disconnect_by_func(self->held, on_held_changed, self);
	g_set_object(&self->held, rooms);
	if (rooms != NULL)
		g_signal_connect(rooms, "items-changed", G_CALLBACK(on_held_changed), self);
}

/**
 * lattice_web_held_count:
 * @self: the backend
 *
 * Returns: how many messages of an earlier run wait in the active account
 */
guint
lattice_web_held_count(
	LatticeWebBackend *self
){
	GListModel *rooms = held_rooms(self);
	guint total = 0;
	guint i;

	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeHeldRoom) held = g_list_model_get_item(rooms, i);

		total += lattice_held_room_get_n_messages(held);
	}
	return total;
}

/* The held messages' page; @card: our own markup (a question), or NULL;
 * @discard: the room whose Discard was pressed once, or NULL. */
static gchar *
render_held(
	LatticeWebBackend *self,
	const gchar       *notice,
	const gchar       *card,
	const gchar       *discard
){
	GListModel *rooms = held_rooms(self);
	guint n = rooms != NULL ? g_list_model_get_n_items(rooms) : 0;
	HtmxDiv *part = htmx_div_new();
	HtmxUl *list = htmx_ul_new();
	guint i;

	lattice_web_dress(part, "held-page", NULL);
	if (notice != NULL)
		lattice_web_adopt(part, lattice_web_dress(htmx_p_new(), "composer-notice", notice));
	if (card != NULL)
	{
		HtmxDiv *holder = htmx_div_new();

		htmx_node_set_html_content(HTMX_NODE(holder), card);
		lattice_web_adopt(part, holder);
	}
	lattice_web_adopt(part, lattice_web_dress(htmx_p_new(), "dim",
	                                          n > 0 ? "These messages were written before lattice closed. Nothing is sent "
	                                                  "unless you say so."
	                                                : "No messages wait from an earlier run."));
	lattice_web_dress(list, "held-rooms", NULL);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeHeldRoom) held = g_list_model_get_item(rooms, i);
		const gchar *room_id = lattice_held_room_get_room_id(held);
		LatticeRoomListItem *item = self->rooms != NULL ? lattice_room_list_model_lookup(self->rooms, room_id) : NULL;
		g_autofree gchar *text = lattice_held_room_describe(held);
		g_autofree gchar *href = lattice_web_url_with("/", "room", room_id);
		g_autofree gchar *chat = lattice_web_url_with("/chat", "room", room_id);
		g_autofree gchar *send = lattice_web_vals("room", room_id, "action", "send", NULL);
		gboolean asked = g_strcmp0(discard, room_id) == 0;
		g_autofree gchar *drop = lattice_web_vals("room", room_id, "action", "discard", "confirmed", asked ? "1" : NULL,
		                                          NULL);
		HtmxLi *li = htmx_li_new();

		lattice_web_adopt(li, lattice_web_pane_link(href, chat, "held-room",
		                                            item != NULL ? lattice_room_list_item_get_name(item) : room_id));
		lattice_web_adopt(li, lattice_web_span(lattice_held_room_get_n_maybe_sent(held) > 0 ? "warning" : "dim", text));
		lattice_web_adopt(li, lattice_web_action_button("Send", "suggested", "/held", send, "#chat", NULL));
		lattice_web_adopt(li, lattice_web_action_button(asked ? "Discard them for good" : "Discard", "destructive", "/held",
		                                                drop, "#chat", NULL));
		lattice_web_adopt(list, li);
	}
	lattice_web_adopt(part, list);
	return lattice_web_render_pane(self, "held-pane", "Messages that were not sent", NULL, lattice_web_finish(part));
}

/* GET /held: the page. */
static HtmxResponse *
handle_held_page(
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
	lattice_web_widgets_hide(self);
	return lattice_web_html(render_held(self, NULL, NULL, NULL));
}

/* Sends what is held in @room_id, or asks (LatticeWebSendAgain, without data). */
static HtmxResponse *
send_held(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);
	g_autoptr(GError) error = NULL;
	g_autofree gchar *card = NULL;

	(void)request;
	(void)thread;
	(void)data;
	if (account == NULL)
		return lattice_web_not_found();
	if (agreed)
		lattice_web_confirm_agree(self, room_id, NULL);
	if (lattice_account_send_held(account, room_id, &error))
		return lattice_web_html(render_held(self, "Sending what waited.", NULL, NULL));
	card = lattice_web_confirm_ask(self, sid, room_id, NULL, "page", error, send_held, NULL, NULL);
	return lattice_web_html(render_held(self, card != NULL ? NULL : error != NULL ? error->message : "Nothing was sent.",
	                                    card, NULL));
}

/* POST /held (room, action=send|discard, confirmed=1 for the second
 * press of Discard): all of one room's messages. */
static HtmxResponse *
handle_held(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeAccount *account;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *action;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sid = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	action = lattice_web_param(request, "action");
	account = lattice_app_get_active_account(self->app);
	if (room_id == NULL || account == NULL)
		return lattice_web_not_found();
	if (g_strcmp0(action, "send") == 0)
	{
		sid = lattice_web_request_sid(self, request);
		return send_held(self, request, room_id, NULL, sid, FALSE, NULL);
	}
	if (g_strcmp0(action, "discard") != 0)
		return lattice_web_not_found();
	if (g_strcmp0(lattice_web_param(request, "confirmed"), "1") != 0)
		return lattice_web_html(render_held(self, "Discard this room's messages for good?", NULL, room_id));
	if (!lattice_account_discard_held(account, room_id, &error))
		return lattice_web_html(render_held(self, error != NULL ? error->message : "Nothing was discarded.", NULL, NULL));
	return lattice_web_html(render_held(self, "Discarded.", NULL, NULL));
}

/* ── one message that failed ─────────────────────────────────────────── */

/* Sends the message @data (its transaction id) again, or asks
 * (LatticeWebSendAgain); the composer and the timeline come back. */
static HtmxResponse *
retry_message(
	LatticeWebBackend *self,
	HtmxRequest       *request,
	const gchar       *room_id,
	const gchar       *thread,
	const gchar       *sid,
	gboolean           agreed,
	gpointer           data
){
	LatticeChatController *controller = lattice_web_controller_for(self, room_id, thread);
	const gchar *body = lattice_web_param(request, "body");
	g_autoptr(GError) error = NULL;
	g_autofree gchar *card = NULL;
	HtmxResponse *response;

	if (body != NULL && (strlen(body) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(body, -1, NULL)))
		body = NULL;
	if (agreed)
		lattice_web_confirm_agree(self, room_id, thread);
	if (lattice_chat_controller_retry(controller, data, &error))
		return lattice_web_composer_and_timeline(self, room_id, thread, body, NULL);
	card = lattice_web_confirm_ask(self, sid, room_id, thread, "composer", error, retry_message, g_strdup(data), g_free);
	response = card != NULL ? lattice_web_composer_asks(self, room_id, thread, body, card)
	                        : lattice_web_composer_and_timeline(self, room_id, thread, body,
	                                                            error != NULL ? error->message : "not sent");
	return response;
}

/* POST /retry, /discard (room, thread, key = the message's transaction id):
 * a row that was not sent. */
static HtmxResponse *
handle_failed(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeChatController *controller;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;
	const gchar *txn_id;
	const gchar *body;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *sid = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	thread = lattice_web_request_thread(self, request, room_id);
	controller = lattice_web_controller_for(self, room_id, thread);
	txn_id = lattice_web_valid_id(lattice_web_param(request, "key"));
	if (controller == NULL || txn_id == NULL)
		return lattice_web_not_found();
	if (g_strcmp0(htmx_request_get_path(request), "/retry") == 0)
	{
		sid = lattice_web_request_sid(self, request);
		return retry_message(self, request, room_id, thread, sid, FALSE, (gpointer)txn_id);
	}
	body = lattice_web_param(request, "body");
	if (body != NULL && (strlen(body) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(body, -1, NULL)))
		body = NULL;
	(void)lattice_chat_controller_discard(controller, txn_id, &error);
	return lattice_web_composer_and_timeline(self, room_id, thread, body, error != NULL ? error->message : NULL);
}

/* ── a changed identity ──────────────────────────────────────────────── */

/**
 * lattice_web_identity_button:
 * @self: the backend
 * @room_id: a room the user is in
 * @user_id: somebody
 *
 * "I understand", when @user_id's identity changed since they were
 * verified or first seen: accepts the new one without verifying it.
 *
 * Returns: (transfer full) (nullable): the button, or %NULL
 */
HtmxButton *
lattice_web_identity_button(
	LatticeWebBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
){
	LatticeSecurityCenter *security = lattice_app_get_security(self->app);
	g_autofree gchar *vals = NULL;

	if (security == NULL || room_id == NULL || user_id == NULL ||
	    lattice_security_center_get_user_trust(security, user_id) != LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
		return NULL;
	vals = lattice_web_vals("room", room_id, "user", user_id, NULL);
	return lattice_web_action_button("I understand, accept the new identity", "act", "/identity", vals, "#chat",
	                                 "The warning goes; they are not verified until you compare emoji with them "
	                                 "in the desktop or terminal app");
}

/* POST /identity (room, user): accepts @user's new identity. */
static HtmxResponse *
handle_identity(
	HtmxRequest *request,
	GHashTable  *params,
	gpointer     user_data
){
	LatticeWebBackend *self = LATTICE_WEB_BACKEND(user_data);
	LatticeSecurityCenter *security;
	HtmxResponse *gate;
	const gchar *room_id;
	const gchar *thread;
	const gchar *user_id;
	const gchar *body;
	g_autoptr(GError) error = NULL;

	(void)params;
	if ((gate = lattice_web_gated(self)) != NULL)
		return gate;
	room_id = lattice_web_request_room(self, request);
	thread = lattice_web_request_thread(self, request, room_id);
	user_id = lattice_web_valid_id(lattice_web_param(request, "user"));
	security = lattice_app_get_security(self->app);
	if (room_id == NULL || user_id == NULL || security == NULL)
		return lattice_web_not_found();
	body = lattice_web_param(request, "body");
	if (body != NULL && (strlen(body) > LATTICE_WEB_MAX_BODY_TEXT || !g_utf8_validate(body, -1, NULL)))
		body = NULL;
	if (lattice_security_center_get_user_trust(security, user_id) != LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
		return lattice_web_html(lattice_web_render_chat(self, room_id, thread, body, "Their identity did not change."));
	(void)lattice_security_center_acknowledge_identity(security, user_id, &error);
	return lattice_web_html(lattice_web_render_chat(self, room_id, thread, body, error != NULL ? error->message
	                                                : "Accepted. They are not verified until you compare emoji with them."));
}

/**
 * lattice_web_confirm_register:
 * @self: the backend
 * @router: the router
 *
 * The routes of this file; the guard runs in front of all of them.
 */
void
lattice_web_confirm_register(
	LatticeWebBackend *self,
	HtmxRouter        *router
){
	htmx_router_post(router, "/send/anyway", handle_send_anyway, self);
	htmx_router_get(router, "/held", handle_held_page, self);
	htmx_router_post(router, "/held", handle_held, self);
	htmx_router_post(router, "/retry", handle_failed, self);
	htmx_router_post(router, "/discard", handle_failed, self);
	htmx_router_post(router, "/identity", handle_identity, self);
}

/**
 * lattice_web_confirm_new_list:
 *
 * Returns: (transfer full): the list the open questions are kept in
 */
GPtrArray *
lattice_web_confirm_new_list(void)
{
	return g_ptr_array_new_with_free_func(confirm_free);
}
