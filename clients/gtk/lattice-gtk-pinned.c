/* lattice-gtk-pinned.c - the pinned messages banner and list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Under the header, when the room has pinned messages: a banner with
 * "Pinned message 1 of 3" and that message on one line.  A click on it
 * jumps to the message (loading history as needed:
 * lattice_gtk_query_jump()) and shows the next pin, the way Element's
 * does; its list button opens every pinned message, newest first, each
 * one a click away from its place in the room and (with the power to)
 * an Unpin.
 *
 * What is pinned, in what order, the rows themselves (fetched when not
 * loaded) and the one-line text are liblattice's
 * (LatticePinnedMessages); this file draws them.  Thread panes have no
 * banner.
 */

#include "lattice-gtk-private.h"

#include <string.h>

/* the message shown in the banner */
static LatticeTimelineItem *
shown_item(
	LatticeGtkChat *chat
){
	GListModel *items = chat->pinned != NULL ? lattice_pinned_messages_get_items(chat->pinned) : NULL;
	guint n = items != NULL ? g_list_model_get_n_items(items) : 0;

	if (n == 0)
		return NULL;
	return g_list_model_get_item(items, MIN(chat->pinned_index, n - 1));
}

static void
jump_to(
	LatticeGtkBackend   *self,
	const gchar         *room_id,
	LatticeTimelineItem *item
){
	lattice_gtk_query_jump(self, room_id, lattice_timeline_item_get_event_id(item),
	                       lattice_timeline_item_get_timestamp(item));
}

/* the banner, as the model is now */
static void
bar_update(
	LatticeGtkChat *chat
){
	GListModel *items = chat->pinned != NULL ? lattice_pinned_messages_get_items(chat->pinned) : NULL;
	guint n = items != NULL ? g_list_model_get_n_items(items) : 0;
	g_autoptr(LatticeTimelineItem) item = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *text = NULL;

	if (chat->pinned_bar == NULL || chat->widgets_gone)
		return;
	gtk_widget_set_visible(chat->pinned_bar, n > 0);
	if (n == 0)
		return;
	if (chat->pinned_index >= n)
		chat->pinned_index = 0;
	item = shown_item(chat);
	title = n > 1 ? g_strdup_printf("Pinned message %u of %u", chat->pinned_index + 1, n) : g_strdup("Pinned message");
	text = lattice_pinned_messages_describe(item);
	gtk_label_set_text(GTK_LABEL(chat->pinned_title), title);
	gtk_label_set_text(GTK_LABEL(chat->pinned_text), text);
	gtk_widget_set_tooltip_text(chat->pinned_show, "Show it in the room (then the next pin)");
}

static void
on_pinned_changed(
	LatticePinnedMessages *pinned,
	gpointer               user_data
){
	(void)pinned;
	bar_update(user_data);
}

/* the banner: to the message, then the next pin */
static void
on_bar_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkChat *chat = user_data;
	g_autoptr(LatticeTimelineItem) item = shown_item(chat);
	guint n = chat->pinned != NULL ? g_list_model_get_n_items(lattice_pinned_messages_get_items(chat->pinned)) : 0;

	(void)button;
	if (item == NULL)
		return;
	jump_to(chat->backend, chat->room_id, item);
	chat->pinned_index = n > 0 ? (chat->pinned_index + 1) % n : 0;
	bar_update(chat);
}

/* ── the list ────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkTarget *target;  /* the room it lists; its pane may close */
	GtkWidget        *list;    /* weak */
	AdwDialog        *dialog;  /* weak */
	gulong            changed_id;
	LatticeTimeFormat time_format;
	LatticeRoom      *room;    /* ref (nullable): of the account it was opened with */
	LatticePinnedMessages *pinned;  /* ref */
} PinList;

static void
pin_list_free(
	gpointer data
){
	PinList *l = data;

	if (l->changed_id != 0)
		g_signal_handler_disconnect(l->pinned, l->changed_id);
	g_object_unref(l->pinned);
	g_clear_object(&l->room);
	lattice_gtk_target_free(l->target);
	g_free(l);
}

static void
on_unpinned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeGtkBackend) backend = user_data;
	g_autoptr(GError) error = NULL;

	if (lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(backend, "Unpinned");
	else
	{
		g_autofree gchar *text = g_strdup_printf("Could not unpin it: %s", error->message);

		lattice_gtk_toast(backend, text);
	}
}

static void
on_unpin_clicked(
	GtkButton *button,
	gpointer   user_data
){
	PinList *l = user_data;

	if (l->room != NULL && lattice_gtk_target_check(l->target))
		lattice_room_set_pinned_async(l->room, g_object_get_data(G_OBJECT(button), "lattice-event"), FALSE, NULL,
		                              on_unpinned, g_object_ref(l->target->backend));
}

static void
on_pin_row(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	PinList *l = user_data;
	LatticeTimelineItem *item = g_object_get_data(G_OBJECT(row), "lattice-item");

	(void)box;
	if (item == NULL)
		return;
	jump_to(l->target->backend, lattice_pinned_messages_get_room_id(l->pinned), item);
	if (l->dialog != NULL)
		adw_dialog_close(l->dialog);
}

/* the rows again (the pins changed, a message arrived) */
static void
pin_list_fill(
	PinList *l
){
	GListModel *items = lattice_pinned_messages_get_items(l->pinned);
	gboolean can_unpin = l->room != NULL && lattice_room_can(l->room, LATTICE_ROOM_PERMISSION_PIN);
	GtkWidget *child;
	guint n;
	guint i;

	if (l->list == NULL)
		return;
	while ((child = gtk_widget_get_first_child(l->list)) != NULL)
		gtk_list_box_remove(GTK_LIST_BOX(l->list), child);
	n = g_list_model_get_n_items(items);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i);
		g_autofree gchar *line = lattice_pinned_messages_describe(item);
		g_autofree gchar *when = lattice_text_time_label(lattice_timeline_item_get_timestamp(item),
		                                                 l->time_format);
		const gchar *sender = lattice_timeline_item_get_sender_name(item);
		const gchar *text = strstr(line, ": ");
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), sender != NULL ? sender
		                              : lattice_timeline_item_get_sender_id(item));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), text != NULL ? text + 2 : line);
		adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 2);
		{
			GtkWidget *time = gtk_label_new(when);

			gtk_widget_add_css_class(time, "dim-label");
			gtk_widget_add_css_class(time, "caption");
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), time);
		}
		if (can_unpin)
		{
			GtkWidget *unpin = gtk_button_new_from_icon_name("view-pin-symbolic");

			gtk_widget_add_css_class(unpin, "flat");
			gtk_widget_set_valign(unpin, GTK_ALIGN_CENTER);
			gtk_widget_set_tooltip_text(unpin, "Unpin");
			g_object_set_data_full(G_OBJECT(unpin), "lattice-event",
			                       g_strdup(lattice_timeline_item_get_event_id(item)), g_free);
			g_signal_connect(unpin, "clicked", G_CALLBACK(on_unpin_clicked), l);
			adw_action_row_add_suffix(ADW_ACTION_ROW(row), unpin);
		}
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), TRUE);
		g_object_set_data_full(G_OBJECT(row), "lattice-item", g_object_ref(item), g_object_unref);
		gtk_list_box_append(GTK_LIST_BOX(l->list), row);
	}
	if (lattice_pinned_messages_get_loading(l->pinned))
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Loading pinned messages\xe2\x80\xa6");
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
		gtk_list_box_append(GTK_LIST_BOX(l->list), row);
	}
	else if (n == 0)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "No pinned messages");
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Pin one from its toolbar or menu.");
		gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), FALSE);
		gtk_list_box_append(GTK_LIST_BOX(l->list), row);
	}
}

static void
on_pin_list_changed(
	LatticePinnedMessages *pinned,
	gpointer               user_data
){
	(void)pinned;
	pin_list_fill(user_data);
}

/**
 * lattice_gtk_pinned_list_show:
 * @chat: a conversation with a room open
 *
 * Every pinned message of the room, newest first: a click shows it in
 * the room, Unpin unpins it.
 *
 * Returns: (transfer none) (nullable): the dialog
 */
AdwDialog *
lattice_gtk_pinned_list_show(
	LatticeGtkChat *chat
){
	PinList *l;
	AdwDialog *dialog;
	GtkWidget *view;
	GtkWidget *scroller;
	GtkWidget *box;

	if (chat->pinned == NULL)
		return NULL;
	l = g_new0(PinList, 1);
	l->target = lattice_gtk_target_new(chat);
	l->time_format = chat->time_format;
	l->room = lattice_app_get_room(chat->backend->app, chat->room_id);
	if (l->room != NULL)
		g_object_ref(l->room);
	l->pinned = g_object_ref(chat->pinned);
	l->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(l->list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(l->list, "boxed-list");
	g_object_add_weak_pointer(G_OBJECT(l->list), (gpointer *)&l->list);
	g_signal_connect(l->list, "row-activated", G_CALLBACK(on_pin_row), l);
	pin_list_fill(l);
	l->changed_id = g_signal_connect(l->pinned, "changed", G_CALLBACK(on_pin_list_changed), l);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	gtk_box_append(GTK_BOX(box), l->list);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), 480);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), box);
	view = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(view), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(view), scroller);
	dialog = adw_dialog_new();
	adw_dialog_set_title(dialog, "Pinned messages");
	adw_dialog_set_content_width(dialog, 480);
	adw_dialog_set_child(dialog, view);
	l->dialog = dialog;
	g_object_add_weak_pointer(G_OBJECT(dialog), (gpointer *)&l->dialog);
	g_object_set_data_full(G_OBJECT(dialog), "lattice-pin-list", l, pin_list_free);
	adw_dialog_present(dialog, chat->backend->window);
	return dialog;
}

static void
on_list_clicked(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_pinned_list_show(user_data);
}

/* ── the banner ──────────────────────────────────────────────────────── */

/**
 * lattice_gtk_pinned_bar_new:
 * @chat: a conversation (not a thread pane)
 *
 * The pinned messages banner, hidden until a room with pins is bound
 * (lattice_gtk_pinned_bar_bind()).
 *
 * Returns: (transfer floating): the banner
 */
GtkWidget *
lattice_gtk_pinned_bar_new(
	LatticeGtkChat *chat
){
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *content = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *lines = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *list;

	gtk_widget_add_css_class(bar, "lattice-pinned-bar");
	gtk_box_append(GTK_BOX(content), gtk_image_new_from_icon_name("view-pin-symbolic"));
	chat->pinned_title = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->pinned_title), 0.0f);
	gtk_widget_add_css_class(chat->pinned_title, "caption");
	gtk_widget_add_css_class(chat->pinned_title, "lattice-pinned-title");
	chat->pinned_text = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(chat->pinned_text), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(chat->pinned_text), PANGO_ELLIPSIZE_END);
	gtk_label_set_single_line_mode(GTK_LABEL(chat->pinned_text), TRUE);
	gtk_box_append(GTK_BOX(lines), chat->pinned_title);
	gtk_box_append(GTK_BOX(lines), chat->pinned_text);
	gtk_widget_set_hexpand(lines, TRUE);
	gtk_box_append(GTK_BOX(content), lines);
	chat->pinned_show = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(chat->pinned_show), content);
	gtk_widget_add_css_class(chat->pinned_show, "flat");
	gtk_widget_set_hexpand(chat->pinned_show, TRUE);
	g_signal_connect(chat->pinned_show, "clicked", G_CALLBACK(on_bar_clicked), chat);
	gtk_box_append(GTK_BOX(bar), chat->pinned_show);
	list = gtk_button_new_from_icon_name("view-list-bullet-symbolic");
	gtk_widget_add_css_class(list, "flat");
	gtk_widget_set_valign(list, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(list, "All pinned messages");
	g_signal_connect(list, "clicked", G_CALLBACK(on_list_clicked), chat);
	gtk_box_append(GTK_BOX(bar), list);
	gtk_widget_set_visible(bar, FALSE);
	chat->pinned_bar = bar;
	return bar;
}

/**
 * lattice_gtk_pinned_bar_bind:
 * @chat: a conversation
 * @room_id: (nullable): the room it now shows, or %NULL
 *
 * The banner follows @room_id's pinned messages (and its list button
 * lists them); %NULL lets go.
 */
void
lattice_gtk_pinned_bar_bind(
	LatticeGtkChat *chat,
	const gchar    *room_id
){
	if (chat->pinned != NULL)
	{
		g_clear_signal_handler(&chat->pinned_changed_id, chat->pinned);
		g_clear_object(&chat->pinned);
	}
	chat->pinned_index = 0;
	if (room_id != NULL && chat->pinned_bar != NULL)
	{
		chat->pinned = lattice_pinned_messages_new(chat->backend->app, room_id);
		chat->pinned_changed_id = g_signal_connect(chat->pinned, "changed", G_CALLBACK(on_pinned_changed), chat);
	}
	bar_update(chat);
}

/**
 * lattice_gtk_pinned_describe:
 * @chat: a conversation
 *
 * For make gui-smoke: "banner shown: Pinned message 1 of 2 | Alice Chen:
 * ..." or "banner hidden".
 *
 * Returns: (transfer full): the description
 */
gchar *
lattice_gtk_pinned_describe(
	LatticeGtkChat *chat
){
	if (chat->pinned_bar == NULL || !gtk_widget_get_visible(chat->pinned_bar))
		return g_strdup("banner hidden");
	return g_strdup_printf("banner shown: %s | %s", gtk_label_get_text(GTK_LABEL(chat->pinned_title)),
	                       gtk_label_get_text(GTK_LABEL(chat->pinned_text)));
}
