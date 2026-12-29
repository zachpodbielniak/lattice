/* lattice-gtk-directory.c - public room directory, create room, direct chat, join
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Dialogs for finding and making rooms, all on the active account's
 * library calls:
 *
 *   directory   a search over lattice_account_query_directory_async(),
 *               a row per LatticePublicRoom (plain text: every field is
 *               the server's) with Join, and "More" while the server has
 *               another page; also opened by /directory
 *   new room    name, topic, public or private, encryption (on by
 *               default for private rooms; it cannot be turned off),
 *               people to invite
 *   direct chat a user id
 *   join        a room address or id
 *
 * A room the user joins or creates is opened once it reaches the room
 * list (the backend's pending room).
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* ── opening the result ──────────────────────────────────────────────── */

static void
open_when_ready(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	if (!lattice_gtk_sidebar_select_room(self, room_id))
	{
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
	}
}

static void
on_room_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *room_id = NULL;

	self = user_data;
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	open_when_ready(self, room_id);
}

/* A new space is shown as one, not opened as a conversation. */
static void
space_ready(
	LatticeGtkBackend *self,
	GObject           *source,
	GAsyncResult      *result,
	gboolean           filled
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *space_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);

	if (space_id == NULL)
		lattice_gtk_toast(self, error->message);
	else
		lattice_gtk_spaces_show_new(self, space_id, filled);
}

static void
on_filled_space_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	space_ready(user_data, source, result, TRUE);
}

static void
on_empty_space_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	space_ready(user_data, source, result, FALSE);
}

static LatticeAccount *
active_or_toast(
	LatticeGtkBackend *self
){
	LatticeAccount *account;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		lattice_gtk_toast(self, "Sign in first");
		return NULL;
	}
	return account;
}

/* ── the directory ───────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	GtkWidget         *search;
	GtkWidget         *list;
	GtkWidget         *more;
	GtkWidget         *status;
	gchar             *next;
	gchar             *term;
	GCancellable      *cancellable;
} Directory;

static void
directory_free(
	gpointer data
){
	Directory *d;

	d = data;
	g_cancellable_cancel(d->cancellable);
	g_object_unref(d->cancellable);
	g_free(d->next);
	g_free(d->term);
	g_free(d);
}

static void
on_join_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Directory *d;
	LatticeAccount *account;

	d = user_data;
	account = active_or_toast(d->self);
	if (account == NULL)
		return;
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	gtk_button_set_label(button, "Joining\xe2\x80\xa6");
	lattice_account_join_room_async(account, g_object_get_data(G_OBJECT(button), "lattice-room"), NULL,
	                                on_room_ready, d->self);
}

/* One result: name, address and member count, topic; all plain text. */
static GtkWidget *
result_row(
	Directory         *d,
	LatticePublicRoom *room
){
	GtkWidget *row;
	GtkWidget *button;
	const gchar *name;
	g_autofree gchar *subtitle = NULL;
	const gchar *alias;

	name = lattice_public_room_get_name(room);
	if (name == NULL)
		name = lattice_public_room_get_canonical_alias(room);
	if (name == NULL)
		name = lattice_public_room_get_room_id(room);
	alias = lattice_public_room_get_canonical_alias(room);
	subtitle = g_strdup_printf("%s%s%u member%s%s%s", alias != NULL ? alias : "", alias != NULL ? " \xc2\xb7 " : "",
	                           lattice_public_room_get_member_count(room),
	                           lattice_public_room_get_member_count(room) == 1 ? "" : "s",
	                           lattice_public_room_get_topic(room) != NULL ? "\n" : "",
	                           lattice_public_room_get_topic(room) != NULL ? lattice_public_room_get_topic(room) : "");
	row = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 3);
	adw_action_row_add_prefix(ADW_ACTION_ROW(row), adw_avatar_new(36, name, TRUE));
	button = gtk_button_new_with_label("Join");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_object_set_data_full(G_OBJECT(button), "lattice-room", g_strdup(lattice_public_room_get_room_id(room)), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_join_clicked), d);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	return row;
}

static void
on_directory_page(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Directory *d;
	g_autoptr(GListModel) rooms = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;
	guint i;

	rooms = lattice_account_query_directory_finish(LATTICE_ACCOUNT(source), result, &next, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	d = user_data;
	if (rooms == NULL)
	{
		gtk_label_set_text(GTK_LABEL(d->status), error->message);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticePublicRoom) room = g_list_model_get_item(rooms, i);

		gtk_list_box_append(GTK_LIST_BOX(d->list), result_row(d, room));
	}
	g_free(d->next);
	d->next = g_steal_pointer(&next);
	gtk_widget_set_visible(d->more, d->next != NULL);
	gtk_label_set_text(GTK_LABEL(d->status), gtk_widget_get_first_child(d->list) == NULL ? "No rooms found" : "");
}

/* Asks for a page: the first of a new search, or the next one. */
static void
directory_query(
	Directory *d,
	gboolean   more
){
	LatticeAccount *account;

	account = active_or_toast(d->self);
	if (account == NULL)
		return;
	if (!more)
	{
		g_cancellable_cancel(d->cancellable);
		g_object_unref(d->cancellable);
		d->cancellable = g_cancellable_new();
		gtk_list_box_remove_all(GTK_LIST_BOX(d->list));
		g_clear_pointer(&d->next, g_free);
		g_free(d->term);
		d->term = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(d->search))));
	}
	gtk_label_set_text(GTK_LABEL(d->status), "Searching\xe2\x80\xa6");
	lattice_account_query_directory_async(account, NULL, *d->term != '\0' ? d->term : NULL, 30,
	                                      more ? d->next : NULL, d->cancellable, on_directory_page, d);
}

static void
on_search(
	GtkWidget *widget,
	gpointer   user_data
){
	(void)widget;
	directory_query(user_data, FALSE);
}

static void
on_more(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	directory_query(user_data, TRUE);
}

/*
 * lattice_gtk_directory_show:
 *
 * The public room directory of the active account's homeserver,
 * searching for @search (or listing) at once.
 */
void
lattice_gtk_directory_show(
	LatticeGtkBackend *self,
	const gchar       *search
){
	AdwDialog *dialog;
	GtkWidget *toolbar;
	GtkWidget *header;
	GtkWidget *column;
	GtkWidget *scroller;
	GtkWidget *clamp;
	Directory *d;

	if (active_or_toast(self) == NULL)
		return;
	d = g_new0(Directory, 1);
	d->self = self;
	d->cancellable = g_cancellable_new();
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, "Explore public rooms");
	adw_dialog_set_content_width(dialog, 560);
	adw_dialog_set_content_height(dialog, 640);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-directory", d, directory_free);

	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	d->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(d->search), "Search rooms");
	gtk_editable_set_text(GTK_EDITABLE(d->search), search != NULL ? search : "");
	gtk_widget_set_hexpand(d->search, TRUE);
	g_signal_connect(d->search, "activate", G_CALLBACK(on_search), d);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), d->search);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_top(column, 12);
	gtk_widget_set_margin_bottom(column, 12);
	gtk_widget_set_margin_start(column, 12);
	gtk_widget_set_margin_end(column, 12);
	d->status = gtk_label_new(NULL);
	gtk_widget_add_css_class(d->status, "dim-label");
	gtk_label_set_wrap(GTK_LABEL(d->status), TRUE);
	gtk_box_append(GTK_BOX(column), d->status);
	d->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(d->list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(d->list, "boxed-list");
	gtk_widget_set_valign(d->list, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(column), d->list);
	d->more = gtk_button_new_with_label("More");
	gtk_widget_set_halign(d->more, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(d->more, FALSE);
	g_signal_connect(d->more, "clicked", G_CALLBACK(on_more), d);
	gtk_box_append(GTK_BOX(column), d->more);
	clamp = adw_clamp_new();
	adw_clamp_set_child(ADW_CLAMP(clamp), column);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);
	gtk_widget_set_vexpand(scroller, TRUE);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroller);
	adw_dialog_set_child(dialog, toolbar);
	adw_dialog_present(dialog, self->window);
	directory_query(d, FALSE);
}

/* ── create room, direct chat, join ──────────────────────────────────── */

static GtkWidget *
form_list(void)
{
	GtkWidget *list;

	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	return list;
}

static GtkWidget *
form_entry(
	GtkWidget   *list,
	const gchar *title
){
	GtkWidget *row;

	row = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	return row;
}

static GtkWidget *
form_switch(
	GtkWidget   *list,
	const gchar *title,
	const gchar *subtitle
){
	GtkWidget *row;

	row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	gtk_list_box_append(GTK_LIST_BOX(list), row);
	return row;
}

static AdwDialog *
form_dialog(
	const gchar *title,
	const gchar *body,
	GtkWidget   *list,
	const gchar *ok
){
	AdwDialog *dialog;

	dialog = adw_alert_dialog_new(title, body);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), list);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "ok", ok, NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "ok", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "ok");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	return dialog;
}

static const gchar *
field(
	AdwDialog   *dialog,
	const gchar *name
){
	GtkWidget *row = g_object_get_data(G_OBJECT(dialog), name);

	return gtk_editable_get_text(GTK_EDITABLE(row));
}

static gboolean
toggle(
	AdwDialog   *dialog,
	const gchar *name
){
	return adw_switch_row_get_active(ADW_SWITCH_ROW(g_object_get_data(G_OBJECT(dialog), name)));
}

static void
on_create_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	g_auto(GStrv) invite = NULL;
	const gchar *name;
	const gchar *topic;

	self = user_data;
	if (g_strcmp0(response, "ok") != 0 || (account = active_or_toast(self)) == NULL)
		return;
	name = field(ADW_DIALOG(dialog), "name");
	topic = field(ADW_DIALOG(dialog), "topic");
	/* invitees: user ids separated by commas or spaces */
	invite = lattice_people_split(field(ADW_DIALOG(dialog), "invite"));
	lattice_account_create_room_async(account, *name != '\0' ? name : NULL, *topic != '\0' ? topic : NULL,
	                                  toggle(ADW_DIALOG(dialog), "public"), toggle(ADW_DIALOG(dialog), "encrypted"),
	                                  (const gchar * const *)invite, NULL, on_room_ready, self);
}

/* A new room: name, topic, public or private, encryption, invitees. */
void
lattice_gtk_create_room_show(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *list;
	GtkWidget *invite;

	if (active_or_toast(self) == NULL)
		return;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	list = form_list();
	gtk_box_append(GTK_BOX(box), list);
	dialog = form_dialog("New room", NULL, box, "Create");
	g_object_set_data(G_OBJECT(dialog), "name", form_entry(list, "Name"));
	g_object_set_data(G_OBJECT(dialog), "topic", form_entry(list, "Topic"));
	g_object_set_data(G_OBJECT(dialog), "public",
	                  form_switch(list, "Public", "Anyone can find and join it"));
	g_object_set_data(G_OBJECT(dialog), "encrypted",
	                  form_switch(list, "End-to-end encryption",
	                              "Recommended; it cannot be turned off later"));
	adw_switch_row_set_active(ADW_SWITCH_ROW(g_object_get_data(G_OBJECT(dialog), "encrypted")), TRUE);
	invite = form_entry(list, "Invite (a name or @user:server, \xe2\x80\xa6)");
	g_object_set_data(G_OBJECT(dialog), "invite", invite);
	gtk_box_append(GTK_BOX(box), lattice_gtk_people_new(self, invite, NULL, TRUE));
	g_signal_connect(dialog, "response", G_CALLBACK(on_create_response), self);
	adw_dialog_present(dialog, self->window);
}

static void
on_create_space_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	GPtrArray *rows;
	g_autoptr(GPtrArray) ids = g_ptr_array_new();
	const gchar *topic;
	guint i;

	self = user_data;
	if (g_strcmp0(response, "ok") != 0 || (account = active_or_toast(self)) == NULL)
		return;
	/* the rooms ticked in the list become the space's first children */
	rows = g_object_get_data(G_OBJECT(dialog), "rooms");
	for (i = 0; rows != NULL && i < rows->len; i++)
		if (adw_switch_row_get_active(ADW_SWITCH_ROW(rows->pdata[i])))
			g_ptr_array_add(ids, g_object_get_data(G_OBJECT(rows->pdata[i]), "lattice-room"));
	g_ptr_array_add(ids, NULL);
	topic = field(ADW_DIALOG(dialog), "topic");
	/* the library validates the name and the rooms before any request */
	lattice_account_create_space_async(account, field(ADW_DIALOG(dialog), "name"), *topic != '\0' ? topic : NULL,
	                                   toggle(ADW_DIALOG(dialog), "public"), (const gchar * const *)ids->pdata,
	                                   NULL, ids->len > 1 ? on_filled_space_ready : on_empty_space_ready, self);
}

/* A new space: name, topic, public or private, and rooms to put in it. */
void
lattice_gtk_create_space_show(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	LatticeAccount *account;
	GListModel *rooms;
	GtkWidget *list;
	GtkWidget *room_list;
	GtkWidget *scroller;
	GtkWidget *box;
	GPtrArray *rows;
	guint i;

	if ((account = active_or_toast(self)) == NULL)
		return;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	list = form_list();
	gtk_box_append(GTK_BOX(box), list);
	dialog = form_dialog("New space", "A space gathers rooms; you can add more later.", box, "Create");
	g_object_set_data(G_OBJECT(dialog), "name", form_entry(list, "Name"));
	g_object_set_data(G_OBJECT(dialog), "topic", form_entry(list, "Topic"));
	g_object_set_data(G_OBJECT(dialog), "public", form_switch(list, "Public", "Anyone can find and join it"));

	/* one switch per joined room (invitations and spaces left out) */
	rows = g_ptr_array_new();
	room_list = form_list();
	rooms = G_LIST_MODEL(lattice_account_get_rooms(account));
	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(rooms, i);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(item);
		GtkWidget *row;

		if (flags & (LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_SMART_FOLDER))
			continue;
		row = form_switch(room_list, lattice_room_list_item_get_name(item), NULL);
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		g_object_set_data_full(G_OBJECT(row), "lattice-room", g_strdup(lattice_room_list_item_get_room_id(item)),
		                       g_free);
		g_ptr_array_add(rows, row);
	}
	if (rows->len > 0)
	{
		GtkWidget *label = gtk_label_new("Add rooms");

		gtk_widget_add_css_class(label, "heading");
		gtk_label_set_xalign(GTK_LABEL(label), 0.0);
		scroller = gtk_scrolled_window_new();
		gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
		gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 240);
		gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
		gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), room_list);
		gtk_box_append(GTK_BOX(box), label);
		gtk_box_append(GTK_BOX(box), scroller);
	}
	else
	{
		g_object_ref_sink(room_list);
		g_object_unref(room_list);
	}
	g_object_set_data_full(G_OBJECT(dialog), "rooms", rows, (GDestroyNotify)g_ptr_array_unref);
	g_signal_connect(dialog, "response", G_CALLBACK(on_create_space_response), self);
	adw_dialog_present(dialog, self->window);
}

static void
on_dm_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	g_autofree gchar *user = NULL;

	self = user_data;
	if (g_strcmp0(response, "ok") != 0 || (account = active_or_toast(self)) == NULL)
		return;
	user = g_strstrip(g_strdup(field(ADW_DIALOG(dialog), "user")));
	lattice_account_create_dm_async(account, user, TRUE, NULL, on_room_ready, self);
}

/* A direct chat with one user. */
void
lattice_gtk_start_dm_show(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *list;
	GtkWidget *user;

	if (active_or_toast(self) == NULL)
		return;
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	list = form_list();
	gtk_box_append(GTK_BOX(box), list);
	dialog = form_dialog("Start a direct chat", NULL, box, "Start");
	user = form_entry(list, "A name or @user:server");
	g_object_set_data(G_OBJECT(dialog), "user", user);
	gtk_box_append(GTK_BOX(box), lattice_gtk_people_new(self, user, NULL, FALSE));
	g_signal_connect(dialog, "response", G_CALLBACK(on_dm_response), self);
	adw_dialog_present(dialog, self->window);
}

static void
on_join_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkBackend *self;
	LatticeAccount *account;
	g_autofree gchar *room = NULL;

	self = user_data;
	if (g_strcmp0(response, "ok") != 0 || (account = active_or_toast(self)) == NULL)
		return;
	room = g_strstrip(g_strdup(field(ADW_DIALOG(dialog), "room")));
	/* what the room is first, then Join or "Ask to join" */
	(void)account;
	lattice_gtk_room_preview_show(self, room);
}

/* Join by address (#room:server) or id (!id:server). */
void
lattice_gtk_join_room_show(
	LatticeGtkBackend *self
){
	AdwDialog *dialog;
	GtkWidget *list;

	if (active_or_toast(self) == NULL)
		return;
	list = form_list();
	dialog = form_dialog("Join a room", NULL, list, "Join");
	g_object_set_data(G_OBJECT(dialog), "room", form_entry(list, "Address (#room:server)"));
	g_signal_connect(dialog, "response", G_CALLBACK(on_join_response), self);
	adw_dialog_present(dialog, self->window);
}
