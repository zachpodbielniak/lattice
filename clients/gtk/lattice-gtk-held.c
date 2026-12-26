/* lattice-gtk-held.c - messages an earlier run did not send
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message that was not sent before lattice ended is held by the library
 * (LatticeHeldRoom, docs/frontends/held-messages.org) and never goes out by
 * itself.  Here the user is told, and decides:
 *
 *   - a banner over the conversation, "3 messages were not sent before
 *     lattice closed", for as long as some account of the user's has any;
 *   - its Review button opens a dialog with one row per room (the account's
 *     name over them, with more than one): Send and Discard;
 *   - messages that may have arrived all the same are asked about before
 *     they are sent again, and discarding always is;
 *   - a room with unverified sessions is opened, and the usual question is
 *     put there.
 *
 * The rows of the timeline are marked too (lattice-gtk-timeline.c).
 */

#include "lattice-gtk-private.h"

/* What the banner follows: the accounts and each one's held rooms. */
struct _LatticeGtkHeld
{
	LatticeGtkBackend *backend;
	GListModel        *accounts;  /* ref (nullable) */
	GPtrArray         *models;    /* GListModel refs, one per account */
	GPtrArray         *followed;  /* LatticeAccount refs: the accounts themselves */
	GtkWidget         *banner;
	guint              refresh_id;
	AdwDialog         *dialog;    /* the open review (its own reference) */
	GtkWidget         *page;
	GPtrArray         *groups;
};

/* One row's room: the dialog's buttons carry it. */
typedef struct
{
	LatticeGtkBackend *backend;    /* ref */
	LatticeAccount    *account;    /* ref (nullable: the demo's screenshot) */
	gchar             *room_id;
	guint              n_messages;
	guint              n_maybe_sent;
} HeldRow;

static void
held_row_free(
	gpointer data
){
	HeldRow *row = data;

	g_object_unref(row->backend);
	g_clear_object(&row->account);
	g_free(row->room_id);
	g_free(row);
}

static HeldRow *
held_row_copy(
	const HeldRow *row
){
	HeldRow *copy = g_new0(HeldRow, 1);

	copy->backend = g_object_ref(row->backend);
	copy->account = row->account != NULL ? g_object_ref(row->account) : NULL;
	copy->room_id = g_strdup(row->room_id);
	copy->n_messages = row->n_messages;
	copy->n_maybe_sent = row->n_maybe_sent;
	return copy;
}

/* The window can still be asked something. */
static gboolean
held_usable(
	const HeldRow *row
){
	return row->backend->window != NULL && !row->backend->closing && !lattice_gtk_is_locked(row->backend);
}

/* "Send anyway" was answered in the room's pane: its messages go now. */
static void
held_resend(
	LatticeGtkChat *chat
){
	LatticeAccount *account = lattice_app_get_active_account(chat->backend->app);
	g_autoptr(GError) error = NULL;

	if (account != NULL && chat->room_id != NULL &&
	    !lattice_account_send_held(account, chat->room_id, &error))
		lattice_gtk_toast(chat->backend, error->message);
}

/*
 * held_send:
 *
 * Sends what @row's room holds.  A room whose sessions need the user's
 * decision first is opened as its own account, and asked about there.
 */
static void
held_send(
	const HeldRow *row
){
	LatticeGtkBackend *self = row->backend;
	LatticeChatController *controller;
	g_autoptr(GError) error = NULL;
	LatticeGtkChat *chat;

	if (row->account == NULL)
		return;
	/* a daemon would refuse with a line of text and no question: what is
	 * known of the room here asks first */
	controller = lattice_app_get_active_account(self->app) == row->account
	             ? lattice_app_get_chat_controller(self->app, row->room_id) : NULL;
	if (controller != NULL && lattice_chat_controller_get_unverified(controller) != NULL)
		g_set_error_literal(&error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                    lattice_chat_controller_get_unverified(controller));
	else if (lattice_account_send_held(row->account, row->room_id, &error))
		return;
	if (!g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	if (self->held->dialog != NULL)
		adw_dialog_close(self->held->dialog);
	lattice_gtk_show_room(self, lattice_account_get_user_id(row->account), row->room_id);
	chat = lattice_gtk_tiles_find(self, row->room_id);
	if (chat != NULL && lattice_app_get_active_account(self->app) == row->account)
		lattice_gtk_unverified_confirm(chat, error->message, held_resend);
	else
		lattice_gtk_toast(self, "Not sent: the room is not listed yet. Try again in a moment");
}

static void
on_send_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	const HeldRow *row = user_data;

	(void)dialog;
	if (g_strcmp0(response, "send") == 0 && held_usable(row))
		held_send(row);
}

static void
on_discard_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	const HeldRow *row = user_data;
	g_autoptr(GError) error = NULL;

	(void)dialog;
	if (g_strcmp0(response, "discard") == 0 && held_usable(row) && row->account != NULL &&
	    !lattice_account_discard_held(row->account, row->room_id, &error))
		lattice_gtk_toast(row->backend, error->message);
}

static void
row_free_closure(
	gpointer  data,
	GClosure *closure
){
	(void)closure;
	held_row_free(data);
}

/* A question about one room's messages; the dialog keeps its own copy of
 * the row, which a refresh of the list may free. */
static void
held_ask(
	const HeldRow *row,
	const gchar   *title,
	const gchar   *body,
	const gchar   *id,
	const gchar   *label,
	GCallback      callback
){
	AdwDialog *dialog = adw_alert_dialog_new(title, body);

	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "_Cancel", id, label, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), id, ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_signal_connect_data(dialog, "response", callback, held_row_copy(row), row_free_closure, 0);
	adw_dialog_present(dialog, row->backend->window);
}

static void
on_send_clicked(
	GtkButton *button,
	gpointer   user_data
){
	const HeldRow *row = user_data;
	g_autofree gchar *body = NULL;

	(void)button;
	if (row->n_maybe_sent == 0)
	{
		held_send(row);
		return;
	}
	body = g_strdup_printf("%u of these messages may have arrived before lattice closed. If you signed in again "
	                       "since, sending can show %s a second time.", row->n_maybe_sent,
	                       row->n_maybe_sent == 1 ? "it" : "them");
	held_ask(row, "Send again?", row->n_messages == 1
	         ? "This message may have arrived before lattice closed. If you signed in again since, sending can show "
	           "it a second time." : body, "send", "_Send", G_CALLBACK(on_send_response));
}

static void
on_discard_clicked(
	GtkButton *button,
	gpointer   user_data
){
	const HeldRow *row = user_data;

	(void)button;
	held_ask(row, row->n_messages == 1 ? "Discard the message?" : "Discard the messages?",
	         "What was not sent is deleted from this device. This cannot be undone.", "discard", "_Discard",
	         G_CALLBACK(on_discard_response));
}

/* Adds a room's row, with its two buttons, to @group; takes @data. */
static void
add_room_row(
	GtkWidget   *group,
	const gchar *name,
	const gchar *text,
	HeldRow     *data
){
	GtkWidget *row = adw_action_row_new();
	GtkWidget *send = gtk_button_new_with_label("Send");
	GtkWidget *discard = gtk_button_new_with_label("Discard");

	/* a room's name is somebody else's text: plain */
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), text);
	if (data->n_maybe_sent > 0)
		adw_action_row_add_prefix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name("dialog-warning-symbolic"));
	gtk_widget_set_valign(send, GTK_ALIGN_CENTER);
	gtk_widget_set_valign(discard, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(send, "suggested-action");
	g_signal_connect(send, "clicked", G_CALLBACK(on_send_clicked), data);
	g_signal_connect(discard, "clicked", G_CALLBACK(on_discard_clicked), data);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), discard);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), send);
	g_object_set_data_full(G_OBJECT(row), "lattice-held-row", data, held_row_free);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
}

static GtkWidget *
add_group(
	LatticeGtkHeld *held,
	const gchar    *title
){
	GtkWidget *group = adw_preferences_group_new();

	if (title != NULL)
		lattice_gtk_group_set_title_plain(group, title);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(held->page), ADW_PREFERENCES_GROUP(group));
	g_ptr_array_add(held->groups, group);
	return group;
}

static LatticeAccount *
account_at(
	LatticeGtkHeld *held,
	guint           i
){
	return g_list_model_get_item(held->accounts, i);
}

/* The dialog's rows, from the accounts' lists as they are now. */
static void
fill_dialog(
	LatticeGtkHeld *held
){
	guint n = held->accounts != NULL ? g_list_model_get_n_items(held->accounts) : 0;
	guint i;
	guint j;

	for (i = 0; i < held->groups->len; i++)
		adw_preferences_page_remove(ADW_PREFERENCES_PAGE(held->page), held->groups->pdata[i]);
	g_ptr_array_set_size(held->groups, 0);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeAccount) account = account_at(held, i);
		GListModel *rooms = lattice_account_get_held_rooms(account);
		GtkWidget *group;

		if (g_list_model_get_n_items(rooms) == 0)
			continue;
		group = add_group(held, n > 1 ? lattice_account_get_user_id(account) : NULL);
		for (j = 0; j < g_list_model_get_n_items(rooms); j++)
		{
			g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(rooms, j);
			const gchar *id = lattice_held_room_get_room_id(room);
			LatticeRoomListModel *list = lattice_account_get_rooms(account);
			LatticeRoomListItem *item = list != NULL ? lattice_room_list_model_lookup(list, id) : NULL;
			g_autofree gchar *text = lattice_held_room_describe(room);
			HeldRow *row = g_new0(HeldRow, 1);

			row->backend = g_object_ref(held->backend);
			row->account = g_object_ref(account);
			row->room_id = g_strdup(id);
			row->n_messages = lattice_held_room_get_n_messages(room);
			row->n_maybe_sent = lattice_held_room_get_n_maybe_sent(room);
			add_room_row(group, item != NULL ? lattice_room_list_item_get_name(item) : id, text, row);
		}
	}
}

/* The review closed: nothing of it is drawn into any more. */
static void
on_dialog_closed(
	AdwDialog *dialog,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->held == NULL || self->held->dialog != dialog)
		return;
	self->held->page = NULL;
	g_ptr_array_set_size(self->held->groups, 0);
	g_clear_object(&self->held->dialog);
}

/* The review's empty dialog, for the rows to go into. */
static void
open_dialog(
	LatticeGtkHeld *held
){
	GtkWidget *toolbar = adw_toolbar_view_new();

	held->dialog = g_object_ref_sink(adw_dialog_new());
	adw_dialog_set_title(held->dialog, "Not Sent");
	adw_dialog_set_content_width(held->dialog, 560);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	held->page = adw_preferences_page_new();
	adw_preferences_page_set_description(ADW_PREFERENCES_PAGE(held->page),
	                                     "lattice closed before these were sent. The conversation may have gone on "
	                                     "since, so nothing is sent until you say so.");
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), held->page);
	adw_dialog_set_child(held->dialog, toolbar);
	g_signal_connect_object(held->dialog, "closed", G_CALLBACK(on_dialog_closed), held->backend, 0);
}

/**
 * lattice_gtk_held_show:
 * @self: the backend
 *
 * Opens the list of rooms with messages that were not sent, to send or
 * discard them.
 *
 * Returns: %FALSE when there are none
 */
gboolean
lattice_gtk_held_show(
	LatticeGtkBackend *self
){
	guint n = 0;
	guint i;

	if (self->held == NULL)
		return FALSE;
	for (i = 0; i < self->held->models->len; i++)
		n += g_list_model_get_n_items(self->held->models->pdata[i]);
	if (n == 0)
		return FALSE;
	if (self->held->dialog != NULL)
		return TRUE;
	open_dialog(self->held);
	fill_dialog(self->held);
	adw_dialog_present(self->held->dialog, self->window);
	return TRUE;
}

static void
on_review_clicked(
	AdwBanner *banner,
	gpointer   user_data
){
	(void)banner;
	(void)lattice_gtk_held_show(user_data);
}

/* The banner's sentence and the open dialog, from the lists. */
static gboolean
refresh_idle(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	LatticeGtkHeld *held = self->held;
	g_autofree gchar *title = NULL;
	guint messages = 0;
	guint i;
	guint j;

	held->refresh_id = 0;
	for (i = 0; i < held->models->len; i++)
	{
		GListModel *rooms = held->models->pdata[i];

		for (j = 0; j < g_list_model_get_n_items(rooms); j++)
		{
			g_autoptr(LatticeHeldRoom) room = g_list_model_get_item(rooms, j);

			messages += lattice_held_room_get_n_messages(room);
		}
	}
	if (held->banner != NULL)
	{
		if (messages > 0)
		{
			title = messages == 1 ? g_strdup("1 message was not sent before lattice closed")
			                      : g_strdup_printf("%u messages were not sent before lattice closed", messages);
			adw_banner_set_title(ADW_BANNER(held->banner), title);
		}
		adw_banner_set_revealed(ADW_BANNER(held->banner), messages > 0);
	}
	if (held->dialog != NULL)
	{
		if (messages > 0)
			fill_dialog(held);
		else
			adw_dialog_close(held->dialog);
	}
	return G_SOURCE_REMOVE;
}

/* A change of any list: looked at once, when all of them are through. */
static void
queue_refresh(
	LatticeGtkHeld *held
){
	if (held->refresh_id == 0)
		held->refresh_id = g_idle_add(refresh_idle, held->backend);
}

static void
on_rooms_items(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)model;
	(void)position;
	(void)removed;
	(void)added;
	queue_refresh(user_data);
}

/* Through a daemon a refusal comes later, as a line of text.  Those of the
 * active account are shown already (lattice-gtk-accounts.c). */
static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	LatticeGtkHeld *held = user_data;

	if (lattice_app_get_active_account(held->backend->app) != account && !lattice_gtk_is_locked(held->backend))
		lattice_gtk_toast(held->backend, message);
}

/* Leaves the lists followed so far. */
static void
unfollow(
	LatticeGtkHeld *held
){
	guint i;

	for (i = 0; i < held->models->len; i++)
		g_signal_handlers_disconnect_by_func(held->models->pdata[i], on_rooms_items, held);
	g_ptr_array_set_size(held->models, 0);
	for (i = 0; i < held->followed->len; i++)
		g_signal_handlers_disconnect_by_func(held->followed->pdata[i], on_action_failed, held);
	g_ptr_array_set_size(held->followed, 0);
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
	LatticeGtkHeld *held = user_data;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	unfollow(held);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeAccount) account = account_at(held, i);
		GListModel *rooms = lattice_account_get_held_rooms(account);

		g_ptr_array_add(held->models, g_object_ref(rooms));
		g_signal_connect(rooms, "items-changed", G_CALLBACK(on_rooms_items), held);
		g_ptr_array_add(held->followed, g_object_ref(account));
		g_signal_connect(account, "action-failed", G_CALLBACK(on_action_failed), held);
	}
	queue_refresh(held);
}

/**
 * lattice_gtk_held_banner_new:
 * @self: the backend
 *
 * Returns: (transfer none): the banner about messages that were not sent
 *   (hidden while there are none)
 */
GtkWidget *
lattice_gtk_held_banner_new(
	LatticeGtkBackend *self
){
	LatticeGtkHeld *held = g_new0(LatticeGtkHeld, 1);

	held->backend = self;
	held->models = g_ptr_array_new_with_free_func(g_object_unref);
	held->followed = g_ptr_array_new_with_free_func(g_object_unref);
	held->groups = g_ptr_array_new();
	held->banner = adw_banner_new("");
	g_object_add_weak_pointer(G_OBJECT(held->banner), (gpointer *)&held->banner);
	adw_banner_set_use_markup(ADW_BANNER(held->banner), FALSE);
	adw_banner_set_button_label(ADW_BANNER(held->banner), "_Review\xe2\x80\xa6");
	g_signal_connect(held->banner, "button-clicked", G_CALLBACK(on_review_clicked), self);
	self->held = held;
	return held->banner;
}

/*
 * lattice_gtk_held_start:
 *
 * Follows the accounts' held messages (not in the demo, which has no
 * accounts).
 */
void
lattice_gtk_held_start(
	LatticeGtkBackend *self
){
	LatticeGtkHeld *held = self->held;

	if (held == NULL || held->accounts != NULL)
		return;
	held->accounts = g_object_ref(lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app)));
	g_signal_connect(held->accounts, "items-changed", G_CALLBACK(on_accounts_items), held);
	on_accounts_items(held->accounts, 0, 0, 0, held);
}

/* The frontend closes. */
void
lattice_gtk_held_stop(
	LatticeGtkBackend *self
){
	LatticeGtkHeld *held = g_steal_pointer(&self->held);

	if (held == NULL)
		return;
	g_clear_handle_id(&held->refresh_id, g_source_remove);
	unfollow(held);
	if (held->accounts != NULL)
		g_signal_handlers_disconnect_by_data(held->accounts, held);
	g_clear_object(&held->accounts);
	g_clear_object(&held->dialog);
	if (held->banner != NULL)
		g_object_remove_weak_pointer(G_OBJECT(held->banner), (gpointer *)&held->banner);
	g_ptr_array_unref(held->models);
	g_ptr_array_unref(held->followed);
	g_ptr_array_unref(held->groups);
	g_free(held);
}

/*
 * lattice_gtk_held_screenshot:
 *
 * LATTICE_SCREENSHOT_HELD (headless screenshots of the demo only): the
 * banner and the dialog with two made-up rooms; "send" asks about the
 * second one.  Nothing is sent: they have no account.
 */
void
lattice_gtk_held_screenshot(
	LatticeGtkBackend *self,
	const gchar       *what
){
	LatticeGtkHeld *held = self->held;
	GtkWidget *group;
	HeldRow *row;

	adw_banner_set_title(ADW_BANNER(held->banner), "3 messages were not sent before lattice closed");
	adw_banner_set_revealed(ADW_BANNER(held->banner), TRUE);
	if (g_strcmp0(what, "banner") == 0)
		return;
	open_dialog(held);
	group = add_group(held, NULL);
	row = g_new0(HeldRow, 1);
	row->backend = g_object_ref(self);
	row->room_id = g_strdup("!releases:lattice.demo");
	row->n_messages = 1;
	add_room_row(group, "Release Planning", "1 message was not sent before lattice closed", row);
	row = held_row_copy(row);
	row->n_messages = 2;
	row->n_maybe_sent = 1;
	add_room_row(group, "Bob",
	             "2 messages were not sent before lattice closed; 1 of them may have been sent already", row);
	adw_dialog_present(held->dialog, self->window);
	if (g_strcmp0(what, "send") == 0)
		on_send_clicked(NULL, row);
}
