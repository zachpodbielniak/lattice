/* lattice-gtk-message-actions.c - what can be done with a message: hover toolbar, menus, dialogs
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A message offers the same actions three ways:
 *
 *   - the toolbar over the highlighted (hovered) message, at its top
 *     right: React, Reply, Reply in thread, Edit (your own), Pin and
 *     Options (Forward, Share, Copy text as, View source, Report, Remove);
 *   - the right-click (long-press) menu: every action;
 *   - (the composer's keys for the newest message, elsewhere).
 *
 * There is one toolbar per conversation, floating in the overlay around
 * the transcript and moved to the row the pointer is over (rows are
 * recycled widgets; a toolbar per row would be rebuilt on every scroll).
 * It stays while the pointer goes from the row onto it and while one of
 * its menus is open.  Which actions show is liblattice's decision
 * (lattice_chat_controller_can_*(), lattice_room_can()); what they do
 * is too (forward, pin, redact, the permalink, the text formats): this
 * file only draws and asks.
 *
 * Menus are buttons in a popover (a list box in a popover selects a row
 * as it opens), with "Copy text as" a second page of a stack, the way a
 * GtkPopoverMenu slides to a submenu.  Popovers are parented to the
 * overlay, never to a row (lattice_gtk_chat_popover_at()).
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* how long the toolbar waits, the pointer gone, before it hides (the way
 * from the row to the toolbar crosses the gap between them) */
#define TOOLBAR_HIDE_MS (150)
#define TOOLBAR_MARGIN  (12)

static void message_action(LatticeGtkChat *chat, LatticeTimelineItem *item, const gchar *action, GtkWidget *anchor);
static void toolbar_hide(LatticeGtkChat *chat);

/* ── small helpers ───────────────────────────────────────────────────── */

static LatticeRoom *
chat_room(
	LatticeGtkChat *chat
){
	return chat->room_id != NULL ? lattice_app_get_room(chat->backend->app, chat->room_id) : NULL;
}

/* a message that exists on the server (not a local echo, not a divider) */
static gboolean
is_sent(
	LatticeTimelineItem *item
){
	const gchar *id = lattice_timeline_item_get_event_id(item);

	return id != NULL && id[0] == '$' && !g_str_has_prefix(id, "$local.");
}

static gboolean
can_pin(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeRoom *room = chat_room(chat);

	return room != NULL && is_sent(item) && lattice_room_can(room, LATTICE_ROOM_PERMISSION_PIN);
}

static gboolean
is_pinned(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeRoom *room = chat_room(chat);

	return room != NULL && lattice_room_is_pinned(room, lattice_timeline_item_get_event_id(item));
}

/* ── View source ─────────────────────────────────────────────────────── */

/* what lattice holds for the event, as plain text */
static void
show_source(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	AdwDialog *dialog;
	GtkWidget *scroller;
	GtkWidget *label;
	g_autofree gchar *text = lattice_timeline_item_describe_source(item);

	label = gtk_label_new(text);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "monospace");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 360);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), label);

	dialog = adw_alert_dialog_new("Message source", NULL);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), scroller);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_set_content_width(dialog, 560);
	adw_dialog_present(dialog, chat->backend->window);
}

/* ── Remove (with a reason) ──────────────────────────────────────────── */

static void
on_remove_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeGtkTarget *target = g_object_get_data(G_OBJECT(dialog), "lattice-target");
	g_autoptr(GError) error = NULL;
	GtkEditable *reason = g_object_get_data(G_OBJECT(dialog), "lattice-reason");
	g_autofree gchar *text = NULL;

	(void)user_data;
	if (g_strcmp0(response, "remove") != 0 || !lattice_gtk_target_check(target))
		return;
	text = g_strstrip(g_strdup(reason != NULL ? gtk_editable_get_text(reason) : ""));
	if (!lattice_chat_controller_redact(target->controller, g_object_get_data(G_OBJECT(dialog), "lattice-event"),
	                                    *text != '\0' ? text : NULL, &error))
		lattice_gtk_target_toast(target, error->message);
}

/* Remove asks first, with an optional reason (it goes with the redaction,
 * for everyone in the room to see) */
static void
ask_remove(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	AdwDialog *dialog;
	GtkWidget *list;
	GtkWidget *reason;
	gboolean own = lattice_timeline_item_get_is_own(item);

	dialog = adw_alert_dialog_new(own ? "Remove your message?" : "Remove this message?",
	                              "It is removed for everyone in the room. This cannot be undone.");
	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	reason = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(reason), "Reason (optional)");
	gtk_list_box_append(GTK_LIST_BOX(list), reason);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), list);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Keep", "remove", "Remove", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "remove", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-event", g_strdup(lattice_timeline_item_get_event_id(item)),
	                       g_free);
	g_object_set_data(G_OBJECT(dialog), "lattice-reason", reason);
	/* the pane may close, or show another room, before the answer */
	g_object_set_data_full(G_OBJECT(dialog), "lattice-target", lattice_gtk_target_new(chat),
	                       (GDestroyNotify)lattice_gtk_target_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_remove_response), NULL);
	adw_dialog_present(dialog, chat->backend->window);
}

/* ── Pin ─────────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	gboolean           pinned;
} PinDone;

static void
on_pinned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PinDone *done = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(done->backend, done->pinned ? "Pinned" : "Unpinned");
	else
	{
		g_autofree gchar *text = g_strdup_printf("Could not %s it: %s", done->pinned ? "pin" : "unpin",
		                                         error->message);

		lattice_gtk_toast(done->backend, text);
	}
	g_object_unref(done->backend);
	g_free(done);
}

static void
set_pinned(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             pinned
){
	LatticeRoom *room = chat_room(chat);
	PinDone *done;

	if (room == NULL)
		return;
	done = g_new0(PinDone, 1);
	done->backend = g_object_ref(chat->backend);
	done->pinned = pinned;
	lattice_room_set_pinned_async(room, lattice_timeline_item_get_event_id(item), pinned, NULL, on_pinned, done);
}

/* ── Share ───────────────────────────────────────────────────────────── */

static void
on_copy_link(
	GtkButton *button,
	gpointer   user_data
){
	/* the backend: the dialog may outlive the pane */
	LatticeGtkBackend *self = user_data;
	const gchar *link = g_object_get_data(G_OBJECT(button), "lattice-link");

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(button)), link);
	lattice_gtk_toast(self, "Link copied");
}

/* a permalink to the message (matrix.to), as a QR code and a link */
static void
show_share(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	const gchar *users[3] = { lattice_timeline_item_get_sender_id(item),
	                          lattice_app_get_own_user_id(chat->backend->app), NULL };
	g_autofree gchar *link = lattice_permalink_for_event(chat->room_id, lattice_timeline_item_get_event_id(item),
	                                                     users);
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *label;
	GtkWidget *copy;

	if (link == NULL)
	{
		lattice_gtk_toast(chat->backend, "This message has no link yet (it is still being sent)");
		return;
	}
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	if (lattice_qr_is_supported())
	{
		g_autoptr(GBytes) payload = g_bytes_new(link, strlen(link));
		g_autoptr(GBytes) modules = NULL;
		guint width = 0;

		modules = lattice_qr_encode(payload, &width, NULL);
		if (modules != NULL)
		{
			g_autoptr(GdkPaintable) qr = lattice_gtk_qr_paintable_new(modules, width);
			GtkWidget *picture = gtk_picture_new_for_paintable(qr);

			gtk_widget_set_size_request(picture, 220, 220);
			gtk_widget_set_halign(picture, GTK_ALIGN_CENTER);
			gtk_widget_add_css_class(picture, "lattice-share-qr");
			gtk_box_append(GTK_BOX(box), picture);
		}
	}
	label = gtk_label_new(link);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_CHAR);
	gtk_widget_add_css_class(label, "monospace");
	gtk_widget_add_css_class(label, "caption");
	gtk_box_append(GTK_BOX(box), label);
	copy = gtk_button_new_with_label("Copy link");
	gtk_widget_add_css_class(copy, "suggested-action");
	gtk_widget_add_css_class(copy, "pill");
	gtk_widget_set_halign(copy, GTK_ALIGN_CENTER);
	g_object_set_data_full(G_OBJECT(copy), "lattice-link", g_strdup(link), g_free);
	g_signal_connect(copy, "clicked", G_CALLBACK(on_copy_link), chat->backend);
	gtk_box_append(GTK_BOX(box), copy);

	dialog = adw_alert_dialog_new("Share message", "Anyone in the room can open it with this link.");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_set_content_width(dialog, 420);
	adw_dialog_present(dialog, chat->backend->window);
	/* the button, not the link (focused, a selectable label selects all) */
	gtk_widget_grab_focus(copy);
}

/* ── Forward ─────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget    *from;     /* the conversation it is forwarded from */
	LatticeTimelineItem *item;     /* ref */
	AdwDialog           *dialog;   /* weak */
	GtkWidget           *list;
	GtkWidget           *search;
	gchar               *to_room;
	gchar               *to_name;
} Forward;

static void
forward_free(
	gpointer data
){
	Forward *f = data;

	lattice_gtk_target_free(f->from);
	g_object_unref(f->item);
	g_free(f->to_room);
	g_free(f->to_name);
	g_free(f);
}

static void forward_to(Forward *f, gboolean confirmed);

/* "Send anyway": the room of the picker (@data) that was chosen. */
static void
forward_again(
	gpointer data
){
	if (gtk_widget_get_parent(GTK_WIDGET(data)) != NULL)
		forward_to(g_object_get_data(G_OBJECT(data), "lattice-forward"), FALSE);
}

static void
on_forward_confirmed(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	Forward *f = user_data;

	(void)dialog;
	if (g_strcmp0(response, "forward") == 0)
		forward_to(f, TRUE);
}

/* the forward made (or asked about: an encrypted message into a room that
 * is not encrypted) */
static void
forward_to(
	Forward  *f,
	gboolean  confirmed
){
	LatticeGtkBackend *self = f->from->backend;
	LatticeChatController *target;
	g_autoptr(LatticeAccount) account = NULL;
	g_autoptr(GError) error = NULL;

	if (!lattice_gtk_target_check(f->from))
		return;
	/* the rooms listed are of the account that was active then */
	account = g_weak_ref_get(&f->from->account);
	if (!f->from->demo && lattice_app_get_active_account(self->app) != account)
	{
		lattice_gtk_toast(self, "Not forwarded: another account is in use now");
		if (f->dialog != NULL)
			adw_dialog_close(f->dialog);
		return;
	}
	target = lattice_app_get_chat_controller(self->app, f->to_room);
	if (target == NULL)
	{
		lattice_gtk_toast(self, "That room cannot be written to");
		return;
	}
	if (!lattice_chat_controller_forward(target, f->item, lattice_chat_controller_get_room_id(f->from->controller),
	                                     confirmed, &error))
	{
		/* two questions share the error; only an encrypted room asks
		 * about its sessions */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION) && f->dialog != NULL &&
		    lattice_chat_controller_get_encrypted(target))
		{
			LatticeGtkTarget *to = lattice_gtk_target_copy(f->from);

			g_set_object(&to->controller, target);
			lattice_gtk_unverified_ask(to, error->message, forward_again, g_object_ref(f->dialog), g_object_unref);
			lattice_gtk_target_free(to);
			return;
		}
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
		{
			AdwDialog *ask = adw_alert_dialog_new("Forward to a room that is not encrypted?", error->message);

			adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(ask), "cancel", "Cancel", "forward", "Forward anyway",
			                               NULL);
			adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(ask), "forward", ADW_RESPONSE_DESTRUCTIVE);
			adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(ask), "cancel");
			adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(ask), "cancel");
			g_signal_connect(ask, "response", G_CALLBACK(on_forward_confirmed), f);
			adw_dialog_present(ask, self->window);
			return;
		}
		lattice_gtk_toast(self, error->message);
		return;
	}
	{
		g_autofree gchar *text = g_strdup_printf("Forwarded to %s", f->to_name);

		lattice_gtk_toast(self, text);
	}
	if (f->dialog != NULL)
		adw_dialog_close(f->dialog);
}

static void
on_forward_row(
	GtkListBox    *list,
	GtkListBoxRow *row,
	gpointer       user_data
){
	Forward *f = user_data;

	(void)list;
	g_free(f->to_room);
	g_free(f->to_name);
	f->to_room = g_strdup(g_object_get_data(G_OBJECT(row), "lattice-room"));
	f->to_name = g_strdup(g_object_get_data(G_OBJECT(row), "lattice-name"));
	forward_to(f, FALSE);
}

/* the search: rooms whose name contains what is typed (case folded) */
static gboolean
forward_filter(
	GtkListBoxRow *row,
	gpointer       user_data
){
	Forward *f = user_data;
	const gchar *typed = gtk_editable_get_text(GTK_EDITABLE(f->search));
	g_autofree gchar *needle = NULL;
	g_autofree gchar *name = NULL;

	if (typed == NULL || *typed == '\0')
		return TRUE;
	needle = g_utf8_casefold(typed, -1);
	name = g_utf8_casefold(g_object_get_data(G_OBJECT(row), "lattice-name"), -1);
	return strstr(name, needle) != NULL;
}

static void
on_forward_search(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	Forward *f = user_data;

	(void)entry;
	gtk_list_box_invalidate_filter(GTK_LIST_BOX(f->list));
}

/* Enter in the search: the first room shown */
static void
on_forward_activate(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	Forward *f = user_data;
	GtkWidget *child;

	/* ::search-changed comes a moment after the typing: without this a
	 * quick Enter takes the first room of the list as it was before */
	on_forward_search(entry, f);
	for (child = gtk_widget_get_first_child(f->list); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (GTK_IS_LIST_BOX_ROW(child) && gtk_widget_get_child_visible(child))
		{
			on_forward_row(GTK_LIST_BOX(f->list), GTK_LIST_BOX_ROW(child), f);
			return;
		}
}

/* Forward: a room to forward to (joined rooms and chats; not spaces or
 * invitations), with a search */
static void
show_forward(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GListModel *rooms = G_LIST_MODEL(lattice_app_get_rooms(chat->backend->app));
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *scroller;
	GtkWidget *header;
	GtkWidget *view;
	Forward *f;
	guint i;

	f = g_new0(Forward, 1);
	f->from = lattice_gtk_target_new(chat);
	f->item = g_object_ref(item);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	f->search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(f->search), "Search rooms");
	gtk_box_append(GTK_BOX(box), f->search);
	f->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(f->list), GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(GTK_LIST_BOX(f->list), TRUE);
	gtk_widget_add_css_class(f->list, "boxed-list");
	for (i = 0; rooms != NULL && i < g_list_model_get_n_items(rooms); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(rooms, i);
		LatticeRoomFlags flags = lattice_room_list_item_get_flags(room);
		const gchar *name = lattice_room_list_item_get_name(room);
		GtkWidget *row;

		if ((flags & (LATTICE_ROOM_FLAGS_SPACE | LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SMART_FOLDER)) != 0)
			continue;
		if (name == NULL || *name == '\0')
			name = lattice_room_list_item_get_room_id(room);
		row = adw_action_row_new();
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
		if ((flags & LATTICE_ROOM_FLAGS_ENCRYPTED) != 0)
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), gtk_image_new_from_icon_name("channel-secure-symbolic"));
		if (g_strcmp0(lattice_room_list_item_get_room_id(room), chat->room_id) == 0)
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "This room");
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
		g_object_set_data_full(G_OBJECT(row), "lattice-room", g_strdup(lattice_room_list_item_get_room_id(room)),
		                       g_free);
		g_object_set_data_full(G_OBJECT(row), "lattice-name", g_strdup(name), g_free);
		gtk_list_box_append(GTK_LIST_BOX(f->list), row);
	}
	gtk_list_box_set_filter_func(GTK_LIST_BOX(f->list), forward_filter, f, NULL);
	g_signal_connect(f->list, "row-activated", G_CALLBACK(on_forward_row), f);
	g_signal_connect(f->search, "search-changed", G_CALLBACK(on_forward_search), f);
	g_signal_connect(f->search, "activate", G_CALLBACK(on_forward_activate), f);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 420);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), f->list);
	gtk_box_append(GTK_BOX(box), scroller);

	view = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), box);
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, "Forward message");
	adw_dialog_set_content_width(dialog, 420);
	adw_dialog_set_child(dialog, view);
	f->dialog = dialog;
	g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&f->dialog);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-forward", f, forward_free);
	adw_dialog_present(dialog, chat->backend->window);
	/* on a phone the rooms first: its keyboard would cover them */
	gtk_widget_grab_focus(lattice_gtk_is_touch() ? f->list : f->search);
}

/* ── the actions ─────────────────────────────────────────────────────── */

static void
copy_as(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	LatticeCopyFormat    format
){
	g_autofree gchar *text = lattice_message_copy_text(lattice_timeline_item_get_body(item),
	                                                   lattice_timeline_item_get_formatted_body(item), format);
	static const gchar *said[] = { "Copied as plain text", "Copied as Markdown", "Copied as org" };

	gdk_clipboard_set_text(gtk_widget_get_clipboard(chat->backend->window), text);
	lattice_gtk_toast(chat->backend, said[format <= LATTICE_COPY_FORMAT_ORG ? format : 0]);
}

/* Whether @item has words of its own (a picture's body is its file name). */
static gboolean
has_text(
	LatticeTimelineItem *item
){
	const gchar *body = lattice_timeline_item_get_body(item);

	return body != NULL && *body != '\0' && lattice_timeline_item_get_media_mxc(item) == NULL;
}

/*
 * show_select_text:
 *
 * The message in a text of its own, where a finger can select part of it:
 * holding a word selects it, its handles take more, and the bar over it
 * copies (lattice-gtk-touch.c).
 */
static void
show_select_text(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	g_autofree gchar *text = lattice_message_copy_text(lattice_timeline_item_get_body(item),
	                                                   lattice_timeline_item_get_formatted_body(item),
	                                                   LATTICE_COPY_FORMAT_PLAIN);
	GtkWidget *view = gtk_text_view_new();
	GtkWidget *scroller = gtk_scrolled_window_new();
	GtkWidget *bars = adw_toolbar_view_new();
	AdwDialog *dialog = adw_dialog_new();

	gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(view)), text, -1);
	gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view), 12);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(view), 24);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view), 16);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(view), 16);
	gtk_accessible_update_property(GTK_ACCESSIBLE(view), GTK_ACCESSIBLE_PROPERTY_LABEL, "The message's text", -1);
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), view);
	gtk_widget_set_vexpand(scroller, TRUE);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(bars), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(bars), scroller);
	adw_dialog_set_title(dialog, "Select text");
	adw_dialog_set_child(dialog, bars);
	adw_dialog_set_content_width(dialog, 480);
	adw_dialog_set_content_height(dialog, 420);
	adw_dialog_present(dialog, chat->backend->window);
}

/*
 * message_action:
 *
 * One action on @item, from the toolbar, its Options menu or the
 * right-click menu (they all end here).  @anchor: the widget the action
 * came from (the emoji chooser points at it).
 */
static void
message_action(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	const gchar         *action,
	GtkWidget           *anchor
){
	const gchar *event_id = lattice_timeline_item_get_event_id(item);
	g_autoptr(GError) error = NULL;

	if (chat->controller == NULL || action == NULL)
		return;
	if (g_str_has_prefix(action, "ai-") && chat->backend->commands != NULL && chat->room_id != NULL)
	{
		/* the library's command, for this pane's room */
		g_autofree gchar *line = g_strdup_printf("%s %s", action, event_id);

		lattice_commands_set_room_id(chat->backend->commands, chat->room_id);
		lattice_commands_run(chat->backend->commands, line);
		return;
	}
	if (strcmp(action, "reply") == 0)
	{
		lattice_chat_controller_set_reply_to(chat->controller, event_id);
		lattice_gtk_composer_type(chat);
	}
	else if (strcmp(action, "thread") == 0 && chat->room_id != NULL)
		lattice_gtk_threads_open(chat->backend, chat->room_id, event_id);
	else if (strcmp(action, "react") == 0)
	{
		gdouble x = anchor != NULL ? gtk_widget_get_width(anchor) / 2.0 : 0;
		gdouble y = anchor != NULL ? gtk_widget_get_height(anchor) : 0;

		lattice_gtk_chat_react_picker(chat, event_id, anchor != NULL ? anchor : chat->overlay, x, y);
	}
	else if (strcmp(action, "edit") == 0)
	{
		g_autofree gchar *text = NULL;

		if (lattice_chat_controller_start_edit(chat->controller, event_id, &text))
		{
			lattice_gtk_composer_begin_edit(chat, text);
			lattice_gtk_composer_type(chat);
		}
	}
	else if (strcmp(action, "pin") == 0)
		set_pinned(chat, item, TRUE);
	else if (strcmp(action, "unpin") == 0)
		set_pinned(chat, item, FALSE);
	else if (strcmp(action, "forward") == 0)
		show_forward(chat, item);
	else if (strcmp(action, "share") == 0)
		show_share(chat, item);
	else if (strcmp(action, "copy-image") == 0)
		lattice_gtk_media_copy_image(chat->backend, lattice_timeline_item_get_media_mxc(item));
	else if (strcmp(action, "save") == 0)
		lattice_gtk_media_save(chat->backend, item);
	else if (strcmp(action, "select-text") == 0)
		show_select_text(chat, item);
	else if (strcmp(action, "copy-plain") == 0)
		copy_as(chat, item, LATTICE_COPY_FORMAT_PLAIN);
	else if (strcmp(action, "copy-markdown") == 0)
		copy_as(chat, item, LATTICE_COPY_FORMAT_MARKDOWN);
	else if (strcmp(action, "copy-org") == 0)
		copy_as(chat, item, LATTICE_COPY_FORMAT_ORG);
	else if (strcmp(action, "source") == 0)
		show_source(chat, item);
	else if (strcmp(action, "report") == 0)
		lattice_gtk_report_show(chat->backend, chat->room_id, event_id, NULL);
	else if (strcmp(action, "retry-decrypt") == 0)
		lattice_gtk_toast(chat->backend,
		                  lattice_app_retry_decryption(chat->backend->app, chat->room_id, event_id)
		                  ? "Asking your key backup for the key\xe2\x80\xa6"
		                  : "Nothing to retry: verify this session or restore your key backup "
		                    "(Security & Privacy)");
	else if (strcmp(action, "retry") == 0)
	{
		lattice_gtk_retry_message(chat, lattice_timeline_item_get_txn_id(item));
	}
	else if (strcmp(action, "remove") == 0)
		ask_remove(chat, item);
}

/*
 * lattice_gtk_message_action:
 *
 * What the message menu's entry @action does on @item ("reply",
 * "thread", "react", "edit", "pin", "unpin", "forward", "share",
 * "select-text", "copy-plain", "copy-markdown", "copy-org", "source", "report",
 * "retry", "retry-decrypt", "remove"): for the normal state's keys.  @anchor: where the
 * emoji chooser points (NULL: the transcript).
 */
void
lattice_gtk_message_action(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	const gchar         *action,
	GtkWidget           *anchor
){
	message_action(chat, item, action, anchor);
}

/* ── menus ───────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkChat      *chat;
	LatticeTimelineItem *item;     /* ref */
	GtkWidget           *popover;
	GtkWidget           *stack;    /* "main" | "copy" */
	GtkWidget           *anchor;   /* weak: where the menu came from */
	gboolean             toolbar;  /* opened from the toolbar (it stays meanwhile) */
	gboolean             touch;    /* a finger held the message */
	gchar               *link;     /* the link it was on */
} Menu;

static void
menu_free(
	gpointer data
){
	Menu *m = data;

	if (m->anchor != NULL)
		g_object_remove_weak_pointer(G_OBJECT(m->anchor), (gpointer *)&m->anchor);
	g_object_unref(m->item);
	g_free(m->link);
	g_free(m);
}

static void
on_menu_item(
	GtkButton *button,
	gpointer   user_data
){
	Menu *m = user_data;
	const gchar *action = g_object_get_data(G_OBJECT(button), "lattice-action");
	LatticeGtkChat *chat = m->chat;
	g_autoptr(LatticeTimelineItem) item = g_object_ref(m->item);
	GtkWidget *anchor = m->anchor;

	if (g_strcmp0(action, "copy-page") == 0)
	{
		gtk_stack_set_visible_child_name(GTK_STACK(m->stack), "copy");
		return;
	}
	if (g_strcmp0(action, "ai-page") == 0)
	{
		gtk_stack_set_visible_child_name(GTK_STACK(m->stack), "ai");
		return;
	}
	if (g_strcmp0(action, "main-page") == 0)
	{
		gtk_stack_set_visible_child_name(GTK_STACK(m->stack), "main");
		return;
	}
	if (g_strcmp0(action, "copy-link") == 0)
	{
		gdk_clipboard_set_text(gtk_widget_get_clipboard(chat->overlay), m->link);
		lattice_gtk_toast(chat->backend, "Link copied");
		gtk_popover_popdown(GTK_POPOVER(m->popover));
		return;
	}
	gtk_popover_popdown(GTK_POPOVER(m->popover));
	message_action(chat, item, action, anchor);
}

/* one menu entry: an icon, a label, an action (@trailing: an arrow, for
 * a page) */
static GtkWidget *
menu_item(
	Menu        *m,
	GtkWidget   *box,
	const gchar *label,
	const gchar *icon,
	const gchar *action
){
	GtkWidget *button = gtk_button_new();
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *text = gtk_label_new(label);

	if (icon != NULL)
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name(icon));
	gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(row), text);
	if (g_strcmp0(action, "copy-page") == 0 || g_strcmp0(action, "ai-page") == 0)
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name("go-next-symbolic"));
	gtk_button_set_child(GTK_BUTTON(button), row);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "lattice-menu-item");
	g_object_set_data(G_OBJECT(button), "lattice-action", (gpointer)action);
	g_signal_connect(button, "clicked", G_CALLBACK(on_menu_item), m);
	gtk_box_append(GTK_BOX(box), button);
	return button;
}

static void
menu_separator(
	GtkWidget *box
){
	GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);

	gtk_widget_set_margin_top(sep, 4);
	gtk_widget_set_margin_bottom(sep, 4);
	gtk_box_append(GTK_BOX(box), sep);
}

static void toolbar_menu_closed(LatticeGtkChat *chat);

static void
on_menu_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	Menu *m = g_object_get_data(G_OBJECT(popover), "lattice-menu");

	(void)user_data;
	if (m != NULL && m->toolbar)
		toolbar_menu_closed(m->chat);
}

/*
 * build_menu:
 *
 * @full: the right-click menu (every action); else the toolbar's Options
 * (what the toolbar does not show itself).  Which entries appear is
 * liblattice's decision.
 */

/*
 * ai_items:
 *
 * The AI page of a message's menu: what the room's kind allows
 * (lattice_ai_feature_allowed_in_room()) for what the message is.  The
 * entries run the library's commands ("ai-summarize $event"), which ask
 * for agreement and show the answer.  Returns how many there are.
 */
static guint
ai_items(
	Menu                *m,
	GtkWidget           *box,
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	LatticeAi *ai = chat->backend->app != NULL ? lattice_app_get_ai(chat->backend->app) : NULL;
	LatticeTimelineItemKind kind = lattice_timeline_item_get_kind(item);
	gboolean thread = lattice_timeline_item_get_thread(item) != NULL ||
	                  lattice_timeline_item_get_thread_root(item) != NULL;
	gboolean link = FALSE;
	guint n = 0;
	GtkWidget *back;

	if (ai == NULL || chat->room_id == NULL || !lattice_ai_get_enabled(ai))
		return 0;
	back = menu_item(m, box, "AI", "go-previous-symbolic", "main-page");
	gtk_widget_add_css_class(back, "lattice-menu-back");
	menu_separator(box);
	if (lattice_timeline_item_get_body(item) != NULL)
	{
		g_auto(GStrv) sites = lattice_config_get_string_list(lattice_app_get_config(chat->backend->app),
		                                                     "media.video.sites");
		g_autofree gchar *found = lattice_video_link_find(lattice_timeline_item_get_body(item),
		                                                  (const gchar * const *)sites);

		link = found != NULL;
	}
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_SUMMARIZE, chat->room_id))
	{
		menu_item(m, box, thread ? "Summarize the thread" : "Summarize", "view-list-symbolic", "ai-summarize");
		n++;
	}
	if (lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_ACTION_ITEMS, chat->room_id))
	{
		menu_item(m, box, "Action items", "object-select-symbolic", "ai-action-items");
		n++;
	}
	if ((kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO || kind == LATTICE_TIMELINE_ITEM_KIND_VIDEO || link) &&
	    lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_MEDIA_SUMMARY, chat->room_id))
	{
		menu_item(m, box, kind == LATTICE_TIMELINE_ITEM_KIND_AUDIO ? "Summarize the audio" : "Summarize the video",
		          "audio-x-generic-symbolic", "ai-media-summary");
		n++;
	}
	if ((kind == LATTICE_TIMELINE_ITEM_KIND_IMAGE || kind == LATTICE_TIMELINE_ITEM_KIND_STICKER) &&
	    lattice_ai_feature_allowed_in_room(ai, LATTICE_AI_FEATURE_DESCRIBE_IMAGE, chat->room_id))
	{
		menu_item(m, box, "Describe the image", "image-x-generic-symbolic", "ai-describe-image");
		n++;
	}
	return n;
}

static GtkWidget *
build_menu(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	gboolean             full,
	gboolean             touch,
	GtkWidget           *anchor,
	gdouble              x,
	gdouble              y
){
	Menu *m = g_new0(Menu, 1);
	GtkWidget *main_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *copy_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *ai_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	guint n_ai;
	GtkWidget *remove;
	GtkWidget *popover;
	LatticeChatController *c = chat->controller;
	gboolean can_reply = lattice_chat_controller_can_reply(c, item);

	m->chat = chat;
	m->item = g_object_ref(item);
	m->toolbar = !full;
	m->touch = touch;
	m->link = touch ? lattice_gtk_touch_link_at(anchor, x, y) : NULL;
	m->anchor = anchor;
	if (anchor != NULL)
		g_object_add_weak_pointer(G_OBJECT(anchor), (gpointer *)&m->anchor);
	m->stack = gtk_stack_new();
	gtk_stack_set_transition_type(GTK_STACK(m->stack), GTK_STACK_TRANSITION_TYPE_SLIDE_LEFT_RIGHT);
	gtk_stack_set_vhomogeneous(GTK_STACK(m->stack), FALSE);
	gtk_stack_set_hhomogeneous(GTK_STACK(m->stack), TRUE);
	gtk_stack_set_interpolate_size(GTK_STACK(m->stack), TRUE);

	if (full)
	{
		if (can_reply)
		{
			menu_item(m, main_box, "React\xe2\x80\xa6", "face-smile-symbolic", "react");
			menu_item(m, main_box, "Reply", "mail-reply-sender-symbolic", "reply");
			/* threads start from the main timeline (no threads in threads) */
			if (chat->thread_root == NULL && lattice_timeline_item_get_thread_root(item) == NULL)
				menu_item(m, main_box, "Reply in thread", "mail-reply-all-symbolic", "thread");
		}
		if (lattice_chat_controller_can_edit(c, item))
			menu_item(m, main_box, "Edit", "document-edit-symbolic", "edit");
		/* a finger cannot select in the message itself */
		if (m->touch)
		{
			if (m->link != NULL)
				menu_item(m, main_box, "Copy link", "insert-link-symbolic", "copy-link");
			if (has_text(item))
			{
				menu_item(m, main_box, "Copy text", "edit-copy-symbolic", "copy-plain");
				menu_item(m, main_box, "Select text\xe2\x80\xa6", "edit-select-all-symbolic", "select-text");
			}
		}
		if (can_pin(chat, item))
		{
			if (is_pinned(chat, item))
				menu_item(m, main_box, "Unpin", "view-pin-symbolic", "unpin");
			else
				menu_item(m, main_box, "Pin", "view-pin-symbolic", "pin");
		}
		if (lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_FAILED)
			menu_item(m, main_box, "Retry sending", "view-refresh-symbolic", "retry");
		menu_separator(main_box);
	}
	if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE)
		menu_item(m, main_box, "Retry decryption", "view-refresh-symbolic", "retry-decrypt");
	if (lattice_chat_controller_can_forward(c, item))
		menu_item(m, main_box, "Forward\xe2\x80\xa6", "mail-forward-symbolic", "forward");
	if (is_sent(item))
		menu_item(m, main_box, "Share\xe2\x80\xa6", "send-to-symbolic", "share");
	if ((lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_IMAGE ||
	     lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_STICKER) &&
	    lattice_timeline_item_get_media_mxc(item) != NULL)
		menu_item(m, main_box, "Copy image", "image-x-generic-symbolic", "copy-image");
	/* a voice message has no other way to be saved */
	if (lattice_timeline_item_get_media_mxc(item) != NULL)
		menu_item(m, main_box, "Save as\xe2\x80\xa6", "folder-download-symbolic", "save");
	menu_item(m, main_box, "Copy text as", "edit-copy-symbolic", "copy-page");
	/* the AI actions this room allows for this message, on a page of their own */
	n_ai = is_sent(item) ? ai_items(m, ai_box, chat, item) : 0;
	if (n_ai > 0)
		menu_item(m, main_box, "AI", "starred-symbolic", "ai-page");
	menu_item(m, main_box, "View source", "text-x-generic-symbolic", "source");
	if (!lattice_timeline_item_get_is_own(item) && is_sent(item))
		menu_item(m, main_box, "Report\xe2\x80\xa6", "dialog-warning-symbolic", "report");
	if (lattice_chat_controller_can_redact(c, item))
	{
		menu_separator(main_box);
		remove = menu_item(m, main_box, "Remove\xe2\x80\xa6", "user-trash-symbolic", "remove");
		gtk_widget_add_css_class(remove, "lattice-menu-destructive");
	}

	/* the "Copy text as" page */
	{
		GtkWidget *back = menu_item(m, copy_box, "Copy text as", "go-previous-symbolic", "main-page");

		gtk_widget_add_css_class(back, "lattice-menu-back");
		menu_separator(copy_box);
		menu_item(m, copy_box, "Plain text", "text-x-generic-symbolic", "copy-plain");
		menu_item(m, copy_box, "Markdown", "text-x-generic-symbolic", "copy-markdown");
		menu_item(m, copy_box, "Org", "text-x-generic-symbolic", "copy-org");
	}
	gtk_stack_add_named(GTK_STACK(m->stack), main_box, "main");
	gtk_stack_add_named(GTK_STACK(m->stack), copy_box, "copy");
	gtk_stack_add_named(GTK_STACK(m->stack), ai_box, "ai");

	popover = lattice_gtk_chat_popover_at(chat, anchor, x, y,
	                                      lattice_gtk_touch_menu_child(chat->backend->window, m->stack));
	m->popover = popover;
	g_object_set_data_full(G_OBJECT(popover), "lattice-menu", m, menu_free);
	g_signal_connect(popover, "closed", G_CALLBACK(on_menu_closed), NULL);
	gtk_widget_add_css_class(popover, "menu");
	gtk_widget_add_css_class(popover, "lattice-message-menu");
	return popover;
}

/**
 * lattice_gtk_chat_show_menu:
 * @chat: the conversation
 * @item: the message right-clicked (or long-pressed)
 * @anchor: the widget the click was on
 * @x: where, in @anchor
 * @y: where, in @anchor
 *
 * The message menu: every action (the toolbar's, its Options', Copy text
 * as, Retry sending).
 *
 * Returns: (transfer none) (nullable): the menu (a popover)
 */
GtkWidget *
lattice_gtk_chat_show_menu(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *anchor,
	gdouble              x,
	gdouble              y
){
	GtkWidget *popover;

	if (chat->controller == NULL)
		return NULL;
	popover = build_menu(chat, item, TRUE, FALSE, anchor, x, y);
	gtk_popover_popup(GTK_POPOVER(popover));
	return popover;
}

/**
 * lattice_gtk_chat_show_touch_menu:
 * @chat: the conversation
 * @item: the message held
 * @anchor: its row
 * @x: where it is held, in @anchor
 * @y: where it is held, in @anchor
 *
 * The message menu for a finger, which cannot select in the message or
 * right-click a link in it: with Copy text, Select text and Copy link.
 *
 * Returns: (transfer none) (nullable): the menu (a popover)
 */
GtkWidget *
lattice_gtk_chat_show_touch_menu(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item,
	GtkWidget           *anchor,
	gdouble              x,
	gdouble              y
){
	GtkWidget *popover;

	if (chat->controller == NULL)
		return NULL;
	popover = build_menu(chat, item, TRUE, TRUE, anchor, x, y);
	gtk_popover_popup(GTK_POPOVER(popover));
	return popover;
}

/* ── the toolbar over the highlighted message ────────────────────────── */

static void
toolbar_set_row(
	LatticeGtkChat *chat,
	GtkWidget      *row
){
	if (chat->toolbar_row == row)
		return;
	if (chat->toolbar_row != NULL)
	{
		gtk_widget_remove_css_class(chat->toolbar_row, "lattice-row-hovered");
		g_object_remove_weak_pointer(G_OBJECT(chat->toolbar_row), (gpointer *)&chat->toolbar_row);
	}
	chat->toolbar_row = row;
	if (row != NULL)
	{
		gtk_widget_add_css_class(row, "lattice-row-hovered");
		g_object_add_weak_pointer(G_OBJECT(row), (gpointer *)&chat->toolbar_row);
	}
}

static void
toolbar_hide(
	LatticeGtkChat *chat
){
	g_clear_handle_id(&chat->toolbar_hide_id, g_source_remove);
	/* GTK looks for what is under the pointer while it unmaps the buttons
	 * one by one, and the message there would fill the toolbar anew
	 * (lattice_gtk_chat_hover_row()): the buttons gone under GTK's loop */
	if (chat->msg_toolbar != NULL && !chat->toolbar_hiding)
	{
		chat->toolbar_hiding = TRUE;
		gtk_widget_set_visible(chat->msg_toolbar, FALSE);
		chat->toolbar_hiding = FALSE;
	}
	toolbar_set_row(chat, NULL);
	g_clear_object(&chat->toolbar_item);
}

/* the pointer is gone a moment: hidden unless it came back (onto the row
 * or the toolbar) or a menu of the toolbar is open */
static gboolean
on_toolbar_hide_timeout(
	gpointer data
){
	LatticeGtkChat *chat = data;
	GtkEventController *row_motion = chat->toolbar_row != NULL
	                                 ? g_object_get_data(G_OBJECT(chat->toolbar_row), "lattice-motion") : NULL;

	chat->toolbar_hide_id = 0;
	if (chat->toolbar_menus > 0)
		return G_SOURCE_REMOVE;
	if ((row_motion != NULL && gtk_event_controller_motion_contains_pointer(GTK_EVENT_CONTROLLER_MOTION(row_motion))) ||
	    gtk_event_controller_motion_contains_pointer(GTK_EVENT_CONTROLLER_MOTION(chat->toolbar_motion)))
		return G_SOURCE_REMOVE;
	toolbar_hide(chat);
	return G_SOURCE_REMOVE;
}

static void
toolbar_hide_soon(
	LatticeGtkChat *chat
){
	if (chat->toolbar_hide_id == 0)
		chat->toolbar_hide_id = g_timeout_add(TOOLBAR_HIDE_MS, on_toolbar_hide_timeout, chat);
}

static void
toolbar_menu_closed(
	LatticeGtkChat *chat
){
	if (chat->toolbar_menus > 0)
		chat->toolbar_menus--;
	toolbar_hide_soon(chat);
}

static void
on_toolbar_button(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	const gchar *action = g_object_get_data(G_OBJECT(button), "lattice-action");
	g_autoptr(LatticeTimelineItem) item = chat->toolbar_item != NULL ? g_object_ref(chat->toolbar_item) : NULL;

	if (item == NULL)
		return;
	if (g_strcmp0(action, "options") == 0)
	{
		GtkWidget *popover = build_menu(chat, item, FALSE, FALSE, GTK_WIDGET(button),
		                                gtk_widget_get_width(GTK_WIDGET(button)) / 2.0,
		                                gtk_widget_get_height(GTK_WIDGET(button)));

		chat->toolbar_menus++;
		gtk_popover_popup(GTK_POPOVER(popover));
		return;
	}
	/* (the emoji chooser points at a place in the overlay, not at the
	 * button: the toolbar may go while it is open) */
	message_action(chat, item, action, GTK_WIDGET(button));
}

static void
toolbar_button(
	LatticeGtkChat *chat,
	const gchar    *icon,
	const gchar    *tooltip,
	const gchar    *action
){
	GtkWidget *b = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(b, "flat");
	gtk_widget_set_tooltip_text(b, tooltip);
	gtk_accessible_update_property(GTK_ACCESSIBLE(b), GTK_ACCESSIBLE_PROPERTY_LABEL, tooltip, -1);
	g_object_set_data(G_OBJECT(b), "lattice-action", (gpointer)action);
	g_signal_connect(b, "clicked", G_CALLBACK(on_toolbar_button), chat);
	gtk_box_append(GTK_BOX(chat->msg_toolbar), b);
}

static void
on_toolbar_enter(
	GtkEventControllerMotion *motion,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	LatticeGtkChat *chat = user_data;

	(void)motion;
	(void)x;
	(void)y;
	g_clear_handle_id(&chat->toolbar_hide_id, g_source_remove);
}

static void
on_toolbar_leave(
	GtkEventControllerMotion *motion,
	gpointer                  user_data
){
	(void)motion;
	toolbar_hide_soon(user_data);
}

/**
 * lattice_gtk_message_toolbar_init:
 * @chat: a conversation (its overlay built)
 *
 * The toolbar over the highlighted message: made once, hidden, in the
 * overlay around the transcript.
 */
void
lattice_gtk_message_toolbar_init(
	LatticeGtkChat *chat
){
	chat->msg_toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	/* weak: a closed pane's widgets go before its chat, whose clean-up
	 * then finds NULL here, not a destroyed toolbar */
	g_object_add_weak_pointer(G_OBJECT(chat->msg_toolbar), (gpointer *)&chat->msg_toolbar);
	gtk_widget_add_css_class(chat->msg_toolbar, "lattice-message-toolbar");
	gtk_widget_set_halign(chat->msg_toolbar, GTK_ALIGN_START);
	gtk_widget_set_valign(chat->msg_toolbar, GTK_ALIGN_START);
	gtk_widget_set_visible(chat->msg_toolbar, FALSE);
	chat->toolbar_motion = gtk_event_controller_motion_new();
	g_signal_connect(chat->toolbar_motion, "enter", G_CALLBACK(on_toolbar_enter), chat);
	g_signal_connect(chat->toolbar_motion, "leave", G_CALLBACK(on_toolbar_leave), chat);
	gtk_widget_add_controller(chat->msg_toolbar, chat->toolbar_motion);
	gtk_overlay_add_overlay(GTK_OVERLAY(chat->overlay), chat->msg_toolbar);
}

/**
 * lattice_gtk_message_toolbar_clear:
 * @chat: a conversation
 *
 * The toolbar hidden and its message let go (a scroll, another room,
 * the conversation going).
 */
void
lattice_gtk_message_toolbar_clear(
	LatticeGtkChat *chat
){
	if (chat->toolbar_menus > 0)
		return;
	toolbar_hide(chat);
}

/* the toolbar's buttons for @item (what liblattice allows) */
static void
toolbar_fill(
	LatticeGtkChat      *chat,
	LatticeTimelineItem *item
){
	GtkWidget *child;
	LatticeChatController *c = chat->controller;

	while ((child = gtk_widget_get_first_child(chat->msg_toolbar)) != NULL)
		gtk_box_remove(GTK_BOX(chat->msg_toolbar), child);
	if (lattice_chat_controller_can_reply(c, item))
	{
		toolbar_button(chat, "face-smile-symbolic", "React", "react");
		toolbar_button(chat, "mail-reply-sender-symbolic", "Reply", "reply");
		if (chat->thread_root == NULL && lattice_timeline_item_get_thread_root(item) == NULL)
			toolbar_button(chat, "mail-reply-all-symbolic", "Reply in thread", "thread");
	}
	if (lattice_chat_controller_can_edit(c, item))
		toolbar_button(chat, "document-edit-symbolic", "Edit", "edit");
	if (can_pin(chat, item))
	{
		gboolean pinned = is_pinned(chat, item);

		toolbar_button(chat, "view-pin-symbolic", pinned ? "Unpin" : "Pin", pinned ? "unpin" : "pin");
		if (pinned)
			gtk_widget_add_css_class(gtk_widget_get_last_child(chat->msg_toolbar), "lattice-pinned");
	}
	toolbar_button(chat, "view-more-symbolic", "Options", "options");
}

/*
 * lattice_gtk_chat_hover_row:
 * @chat: a conversation
 * @row: a transcript row the pointer entered
 *
 * Highlights the row's message and puts the toolbar at its top right
 * (half over its top edge); nothing for a divider, a day, a state change.
 */
void
lattice_gtk_chat_hover_row(
	LatticeGtkChat *chat,
	GtkWidget      *row
){
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");
	graphene_rect_t bounds;
	gint width = 0;
	gint height = 0;
	gint overlay_width;
	gint x;
	gint y;

	if (chat->msg_toolbar == NULL || chat->controller == NULL || chat->toolbar_menus > 0 || chat->toolbar_hiding)
		return;
	g_clear_handle_id(&chat->toolbar_hide_id, g_source_remove);
	if (item == NULL || !gtk_widget_get_mapped(row) || lattice_timeline_item_is_virtual(item) ||
	    lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_STATE ||
	    !gtk_widget_compute_bounds(row, chat->overlay, &bounds))
	{
		toolbar_hide(chat);
		return;
	}
	if (chat->toolbar_item != item)
	{
		g_set_object(&chat->toolbar_item, item);
		toolbar_fill(chat, item);
	}
	toolbar_set_row(chat, row);
	/* shown first (GTK measures a hidden widget as nothing), and without
	 * the margins that place it: a measurement includes them, so the
	 * last placement would count in its size and push it ever higher */
	gtk_widget_set_margin_start(chat->msg_toolbar, 0);
	gtk_widget_set_margin_top(chat->msg_toolbar, 0);
	gtk_widget_set_visible(chat->msg_toolbar, TRUE);
	gtk_widget_measure(chat->msg_toolbar, GTK_ORIENTATION_HORIZONTAL, -1, NULL, &width, NULL, NULL);
	gtk_widget_measure(chat->msg_toolbar, GTK_ORIENTATION_VERTICAL, width, NULL, &height, NULL, NULL);
	overlay_width = gtk_widget_get_width(chat->overlay);
	x = (gint)(bounds.origin.x + bounds.size.width) - width - TOOLBAR_MARGIN;
	x = CLAMP(x, 4, MAX(4, overlay_width - width - 4));
	/* half over the message's top edge, inside the transcript */
	y = (gint)bounds.origin.y - height / 2;
	y = MAX(y, 2);
	gtk_widget_set_margin_start(chat->msg_toolbar, x);
	gtk_widget_set_margin_top(chat->msg_toolbar, y);
}

/**
 * lattice_gtk_chat_leave_row:
 * @chat: a conversation
 * @row: the row the pointer left
 *
 * The toolbar goes a moment later, unless the pointer went onto it.
 */
void
lattice_gtk_chat_leave_row(
	LatticeGtkChat *chat,
	GtkWidget      *row
){
	if (row == chat->toolbar_row)
		toolbar_hide_soon(chat);
}

/**
 * lattice_gtk_message_toolbar_describe:
 * @chat: a conversation
 *
 * For make gui-smoke: "toolbar shown|hidden: react, reply, ...".
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_gtk_message_toolbar_describe(
	LatticeGtkChat *chat
){
	GString *s = g_string_new(NULL);
	GtkWidget *child;

	g_string_append(s, chat->msg_toolbar != NULL && gtk_widget_get_visible(chat->msg_toolbar) ? "shown" : "hidden");
	for (child = chat->msg_toolbar != NULL ? gtk_widget_get_first_child(chat->msg_toolbar) : NULL; child != NULL;
	     child = gtk_widget_get_next_sibling(child))
		g_string_append_printf(s, "%s%s", child == gtk_widget_get_first_child(chat->msg_toolbar) ? ": " : ", ",
		                       (const gchar *)g_object_get_data(G_OBJECT(child), "lattice-action"));
	return g_string_free(s, FALSE);
}

/**
 * lattice_gtk_message_menu_describe:
 * @popover: a menu from lattice_gtk_chat_show_menu()
 *
 * For make gui-smoke: the menu's entries, "react, reply, ..., remove".
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_gtk_message_menu_describe(
	GtkWidget *popover
){
	Menu *m = g_object_get_data(G_OBJECT(popover), "lattice-menu");
	GString *s = g_string_new(NULL);
	GtkWidget *page;
	GtkWidget *child;

	if (m == NULL)
		return g_string_free(s, FALSE);
	for (page = gtk_widget_get_first_child(m->stack); page != NULL; page = gtk_widget_get_next_sibling(page))
		for (child = gtk_widget_get_first_child(page); child != NULL; child = gtk_widget_get_next_sibling(child))
		{
			const gchar *a = g_object_get_data(G_OBJECT(child), "lattice-action");

			if (a != NULL)
				g_string_append_printf(s, "%s%s", s->len > 0 ? ", " : "", a);
		}
	return g_string_free(s, FALSE);
}

/**
 * lattice_gtk_message_menu_activate:
 * @popover: a menu from lattice_gtk_chat_show_menu()
 * @action: one of its entries ("copy-markdown", "pin", ...)
 *
 * For make gui-smoke: the entry clicked, the way a click does.
 *
 * Returns: whether the menu has the entry
 */
gboolean
lattice_gtk_message_menu_activate(
	GtkWidget   *popover,
	const gchar *action
){
	Menu *m = g_object_get_data(G_OBJECT(popover), "lattice-menu");
	GtkWidget *page;
	GtkWidget *child;

	if (m == NULL)
		return FALSE;
	for (page = gtk_widget_get_first_child(m->stack); page != NULL; page = gtk_widget_get_next_sibling(page))
		for (child = gtk_widget_get_first_child(page); child != NULL; child = gtk_widget_get_next_sibling(child))
			if (g_strcmp0(g_object_get_data(G_OBJECT(child), "lattice-action"), action) == 0)
			{
				g_signal_emit_by_name(child, "clicked");
				return TRUE;
			}
	return FALSE;
}
