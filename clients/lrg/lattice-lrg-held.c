/* lattice-lrg-held.c - messages an earlier run did not send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library holds what was not sent before lattice ended (LatticeHeldRoom,
 * docs/frontends/held-messages.org); nothing of it goes out by itself.  A
 * line over the conversation says how many there are, for as long as an
 * account of the user's has any, and a click on it opens the page: Send and
 * Discard for each room.  What may have arrived all the same is asked about
 * before it is sent again, and discarding always is.  A room with unverified
 * sessions is opened, and the question about them is put there.
 */

#include "lattice-lrg-private.h"

#include <string.h>

/* One room of the page, by its place in the buttons' ids. */
typedef struct
{
	LatticeLrgBackend *self;
	LatticeAccount    *account;
	gchar             *room_id;
	guint              n_messages;
	guint              n_maybe_sent;
	gchar             *sessions;     /* the unverified ones a question about it names */
} HeldRoom;

static void
held_room_free(
	gpointer data
){
	HeldRoom *h = data;

	g_object_unref(h->self);
	g_object_unref(h->account);
	g_free(h->room_id);
	g_free(h->sessions);
	g_free(h);
}

static HeldRoom *
held_room_new(
	LatticeLrgBackend *self,
	LatticeAccount    *account,
	const gchar       *room_id,
	guint              n_messages,
	guint              n_maybe_sent
){
	HeldRoom *h = g_new0(HeldRoom, 1);

	h->self = g_object_ref(self);
	h->account = g_object_ref(account);
	h->room_id = g_strdup(room_id);
	h->n_messages = n_messages;
	h->n_maybe_sent = n_maybe_sent;
	return h;
}

/* The accounts that are signed in; none in the demo. */
static GListModel *
accounts_of(
	LatticeLrgBackend *self
){
	return self->app != NULL ? lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app)) : NULL;
}

/*
 * lattice_lrg_held_hint:
 *
 * Returns: (transfer full) (nullable): how many messages wait, or NULL for none
 */
gchar *
lattice_lrg_held_hint(
	LatticeLrgBackend *self
){
	GListModel *accounts = accounts_of(self);
	guint messages = 0;
	guint i;
	guint j;

	for (i = 0; accounts != NULL && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		GListModel *rooms = lattice_account_get_held_rooms(account);

		for (j = 0; j < g_list_model_get_n_items(rooms); j++)
		{
			g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(rooms, j);

			messages += lattice_held_room_get_n_messages(room);
		}
	}
	if (messages == 0)
		return NULL;
	return messages == 1 ? g_strdup("1 message was not sent before lattice closed: send or discard it")
	                     : g_strdup_printf("%u messages were not sent before lattice closed: send or discard them", messages);
}

static void
held_fill(
	LatticeLrgForm *form
){
	GListModel *accounts = accounts_of(form->self);
	GPtrArray *held = form->data;
	guint i;
	guint j;

	g_ptr_array_set_size(held, 0);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
	                           "lattice closed before these were sent. The conversation may have gone on since, so nothing is sent "
	                           "until you say so.", NULL);
	for (i = 0; accounts != NULL && i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		GListModel *rooms = lattice_account_get_held_rooms(account);
		LatticeRoomListModel *list = lattice_account_get_rooms(account);

		for (j = 0; j < g_list_model_get_n_items(rooms); j++)
		{
			g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(rooms, j);
			const gchar *id = lattice_held_room_get_room_id(room);
			LatticeRoomListItem *item = list != NULL ? lattice_room_list_model_lookup(list, id) : NULL;
			g_autofree gchar *text = lattice_held_room_describe(room);
			g_autofree gchar *send = g_strdup_printf("send:%u", held->len);
			g_autofree gchar *discard = g_strdup_printf("discard:%u", held->len);
			LatticeLrgFormRow *row;

			/* with more than one account, whose room it is */
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL,
			                           item != NULL ? lattice_room_list_item_get_name(item) : id,
			                           g_list_model_get_n_items(accounts) > 1 ? lattice_account_get_user_id(account) : NULL);
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, send, "Send now", text);
			row->value = g_strdup("Send");
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, discard, "Discard",
			                           "They are deleted from this device.");
			row->value = g_strdup("Discard");
			row->danger = TRUE;
			g_ptr_array_add(held, held_room_new(form->self, account, id, lattice_held_room_get_n_messages(room),
			                                    lattice_held_room_get_n_maybe_sent(room)));
		}
	}
	if (held->len == 0)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "Nothing waits any more.", NULL);
}

/* The account the question was about is still the one that is shown. */
static gboolean
still_shown(
	const HeldRoom *h
){
	return h->self->app != NULL && !lattice_lrg_is_locked(h->self) &&
	       lattice_app_get_active_account(h->self->app) == h->account;
}

static void
on_unverified(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	HeldRoom *h = user_data;
	LatticeChatController *controller = yes && still_shown(h) ? lattice_app_get_chat_controller(self->app, h->room_id) : NULL;
	g_autoptr(GError) error = NULL;

	if (controller != NULL)
	{
		(void)lattice_chat_controller_accept_unverified_seen(controller, h->sessions);
		if (!lattice_account_send_held(h->account, h->room_id, &error))
			lattice_lrg_set_status(self, error->message);
	}
	held_room_free(h);
}

/*
 * send_room:
 *
 * Sends what @h's room holds.  When its sessions need the user's decision
 * first, the room is opened, as the account it is of, and asked about.
 */
static void
send_room(
	const HeldRoom *h
){
	LatticeLrgBackend *self = h->self;
	LatticeChatController *controller = lattice_app_get_active_account(self->app) == h->account
	                                    ? lattice_app_get_chat_controller(self->app, h->room_id) : NULL;
	g_autoptr(GError) error = NULL;
	HeldRoom *about;

	/* a daemon would refuse with a line of text and no question: what is
	 * known of the room here asks first */
	if (controller != NULL && lattice_chat_controller_get_unverified(controller) != NULL)
		g_set_error_literal(&error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                    lattice_chat_controller_get_unverified(controller));
	else if (lattice_account_send_held(h->account, h->room_id, &error))
		return;
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		lattice_lrg_set_status(self, error->message);
		return;
	}
	/* the page and its rows, @h among them, go with it */
	about = held_room_new(self, h->account, h->room_id, h->n_messages, h->n_maybe_sent);
	lattice_lrg_close_forms(self);
	(void)lattice_account_manager_set_active(lattice_app_get_accounts(self->app), lattice_account_get_user_id(about->account), NULL);
	lattice_lrg_open_room(self, about->room_id);
	controller = lattice_app_get_chat_controller(self->app, about->room_id);
	if (controller != NULL)
	{
		/* held messages are refused without their controller being asked */
		if (lattice_chat_controller_get_unverified_key(controller) == NULL)
			g_signal_emit_by_name(controller, "check-trust");
		about->sessions = g_strdup(lattice_chat_controller_get_unverified_key(controller));
	}
	lattice_lrg_ask_text(self, "Send to unverified devices?", error->message, "Send anyway", on_unverified, about, held_room_free);
}

static void
on_send_again(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	HeldRoom *h = user_data;

	if (yes && self->app != NULL && !lattice_lrg_is_locked(self))
		send_room(h);
	held_room_free(h);
}

static void
on_discard(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	HeldRoom *h = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && self->app != NULL && !lattice_lrg_is_locked(self) &&
	    !lattice_account_discard_held(h->account, h->room_id, &error))
		lattice_lrg_set_status(self, error->message);
	held_room_free(h);
}

static void
held_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	GPtrArray *held = form->data;
	const gchar *colon = strchr(id, ':');
	guint64 index = 0;
	const HeldRoom *h;

	if (colon == NULL || !g_ascii_string_to_unsigned(colon + 1, 10, 0, G_MAXUINT, &index, NULL) || index >= held->len)
		return;
	h = held->pdata[index];
	if (g_str_has_prefix(id, "discard:"))
		lattice_lrg_ask_full(form, h->n_messages == 1 ? "Discard the message?" : "Discard the messages?",
		                     "What was not sent is deleted from this device. This cannot be undone.", "Discard", on_discard,
		                     held_room_new(h->self, h->account, h->room_id, h->n_messages, h->n_maybe_sent), held_room_free);
	else if (h->n_maybe_sent > 0)
	{
		g_autofree gchar *text = h->n_messages == 1
			? g_strdup("This message may have arrived before lattice closed. If you signed in again since, sending can show it a second time.")
			: g_strdup_printf("%u of these messages may have arrived before lattice closed. If you signed in again since, sending "
			                  "can show %s a second time.", h->n_maybe_sent, h->n_maybe_sent == 1 ? "it" : "them");

		lattice_lrg_ask_full(form, "Send again?", text, "Send", on_send_again,
		                     held_room_new(h->self, h->account, h->room_id, h->n_messages, h->n_maybe_sent), held_room_free);
	}
	else
		send_room(h);
}

static const LatticeLrgFormFuncs held_funcs = { .name = "held", .fill = held_fill, .act = held_act };

/* The page: every room with messages that were not sent. */
void
lattice_lrg_open_held(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = lattice_lrg_open_form(self, &held_funcs, "Not sent", g_ptr_array_new_with_free_func(held_room_free),
	                                             (GDestroyNotify)g_ptr_array_unref);

	if (form != NULL)
		form->small = TRUE;
}

/* A room has more or fewer of them: the line over the conversation, and the page. */
static void
on_rooms_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgBackend *self = user_data;
	LatticeLrgForm *form = lattice_lrg_form_top(self);

	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	if (form != NULL && form->funcs == &held_funcs)
		lattice_lrg_form_update(form);
	lattice_lrg_shell_relayout(self);
}

/* Through a daemon a refusal comes later, as a line of text.  Those of the
 * active account are shown already (lattice-lrg-accounts.c). */
static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	LatticeLrgBackend *self = user_data;

	if (lattice_app_get_active_account(self->app) != account && !lattice_lrg_is_locked(self))
		lattice_lrg_set_status(self, message);
}

static void
unfollow(
	LatticeLrgBackend *self
){
	guint i;

	/* the lists and their accounts */
	for (i = 0; self->held_models != NULL && i < self->held_models->len; i++)
	{
		g_signal_handlers_disconnect_by_func(self->held_models->pdata[i], on_rooms_items, self);
		g_signal_handlers_disconnect_by_func(self->held_models->pdata[i], on_action_failed, self);
	}
	g_clear_pointer(&self->held_models, g_ptr_array_unref);
}

/* An account signed in or out: every account's list is followed. */
static void
on_accounts_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeLrgBackend *self = user_data;
	guint i;

	unfollow(self);
	self->held_models = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(model, i);
		GListModel *rooms = lattice_account_get_held_rooms(account);

		g_ptr_array_add(self->held_models, g_object_ref(rooms));
		g_signal_connect(rooms, "items-changed", G_CALLBACK(on_rooms_items), self);
		g_ptr_array_add(self->held_models, g_object_ref(account));
		g_signal_connect(account, "action-failed", G_CALLBACK(on_action_failed), self);
	}
	on_rooms_items(model, position, removed, added, self);
}

void
lattice_lrg_held_start(
	LatticeLrgBackend *self
){
	GListModel *accounts = accounts_of(self);

	g_signal_connect(accounts, "items-changed", G_CALLBACK(on_accounts_items), self);
	on_accounts_items(accounts, 0, 0, 0, self);
}

void
lattice_lrg_held_stop(
	LatticeLrgBackend *self
){
	unfollow(self);
	g_signal_handlers_disconnect_by_func(accounts_of(self), on_accounts_items, self);
}
