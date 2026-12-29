/* lattice-gtk-room-info.c - the room info sidebar
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The pane at the window's end (the threads pane's split, page "info")
 * shows the open room, drawn from the library's LatticeRoomSidebar:
 *
 *   the header     avatar, name, badges (encryption, history), topic
 *   Favourite      a switch (the room's m.favourite group)
 *   entries        Invite, People, Threads, Pinned messages, Files,
 *                  Extensions, Search, Copy link, Polls, Export chat,
 *                  Settings, Leave room: counts and sensitivity are the
 *                  library's; Leave asks first
 *   widgets        the room's sidebar widgets (every room's and its own),
 *                  with "Add widget"
 *
 * Entries that list things push a page on an AdwNavigationView: People
 * (the members), Pinned messages, Files, Polls and Extensions (the last
 * three are widgets made for the room, drawn as cards).  Threads switches
 * to the threads pane's list, which has a way back here.
 *
 * Everything is plain text; the decisions are the library's.
 */

#include "lattice-gtk-private.h"

#include <string.h>

struct _LatticeGtkRoomInfo
{
	LatticeGtkBackend  *backend;
	LatticeRoomSidebar *sidebar;    /* ref, the open room's; NULL until the pane needs it */
	gchar              *next_room;  /* the open room, while @sidebar is not its */
	gulong              changed_id;
	gulong              widgets_id;
	AdwNavigationView  *nav;
	GtkWidget          *avatar;
	GtkWidget          *name;
	GtkWidget          *badges;
	GtkWidget          *topic;
	GtkWidget          *favourite;  /* AdwSwitchRow */
	gboolean            quiet;
	GtkWidget          *entries;    /* GtkBox of GtkListBox, one per section */
	GtkWidget          *widgets;    /* GtkBox of cards */
	GtkWidget          *empty;      /* "no room" page */
	GtkWidget          *stack;      /* "room" | "none" */
};

static void fill_entries(LatticeGtkRoomInfo *info);
static void follow_room(LatticeGtkRoomInfo *info);

/* a plain-text label: never markup */
static GtkWidget *
text_label(
	const gchar *text,
	const gchar *css,
	gboolean     wrap
){
	GtkWidget *label = gtk_label_new(text != NULL ? text : "");

	gtk_label_set_use_markup(GTK_LABEL(label), FALSE);
	gtk_label_set_wrap(GTK_LABEL(label), wrap);
	if (wrap)
		gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	else
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	if (css != NULL)
		gtk_widget_add_css_class(label, css);
	return label;
}

static GtkWidget *
pill(
	const gchar *icon,
	const gchar *text
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);

	gtk_widget_add_css_class(box, "lattice-room-badge");
	gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(icon));
	gtk_box_append(GTK_BOX(box), text_label(text, NULL, FALSE));
	return box;
}

/* ── the header ──────────────────────────────────────────────────────── */

static void
fill_header(
	LatticeGtkRoomInfo *info
){
	LatticeRoomSidebar *s = info->sidebar;
	GtkWidget *child;

	adw_avatar_set_text(ADW_AVATAR(info->avatar), lattice_room_sidebar_get_name(s));
	if (lattice_room_sidebar_get_avatar_mxc(s) != NULL)
		lattice_gtk_media_load_avatar(info->backend, info->avatar, lattice_room_sidebar_get_avatar_mxc(s));
	else
		adw_avatar_set_custom_image(ADW_AVATAR(info->avatar), NULL);
	gtk_label_set_text(GTK_LABEL(info->name), lattice_room_sidebar_get_name(s));
	while ((child = gtk_widget_get_first_child(info->badges)) != NULL)
		adw_wrap_box_remove(ADW_WRAP_BOX(info->badges), child);
	adw_wrap_box_append(ADW_WRAP_BOX(info->badges),
	                    pill(lattice_room_sidebar_get_encrypted(s) ? "channel-secure-symbolic" : "channel-insecure-symbolic",
	                         lattice_room_sidebar_get_encryption_label(s)));
	if (lattice_room_sidebar_get_history_label(s) != NULL)
		adw_wrap_box_append(ADW_WRAP_BOX(info->badges), pill("document-open-recent-symbolic",
		                                                     lattice_room_sidebar_get_history_label(s)));
	if (lattice_room_sidebar_get_join_label(s) != NULL)
		adw_wrap_box_append(ADW_WRAP_BOX(info->badges), pill("system-users-symbolic",
		                                                     lattice_room_sidebar_get_join_label(s)));
	if (lattice_room_sidebar_get_topic(s) != NULL)
		gtk_button_set_label(GTK_BUTTON(info->topic), lattice_room_sidebar_get_topic(s));
	else
		gtk_button_set_label(GTK_BUTTON(info->topic), lattice_room_sidebar_get_can_set_topic(s) ? "Add topic" : "");
	gtk_widget_set_visible(info->topic, lattice_room_sidebar_get_topic(s) != NULL ||
	                                    lattice_room_sidebar_get_can_set_topic(s));
	gtk_widget_set_sensitive(info->topic, lattice_room_sidebar_get_can_set_topic(s));
	info->quiet = TRUE;
	adw_switch_row_set_active(ADW_SWITCH_ROW(info->favourite), lattice_room_sidebar_get_favourite(s));
	info->quiet = FALSE;
}

static void
on_sidebar_changed(
	LatticeRoomSidebar *sidebar,
	gpointer            user_data
){
	(void)sidebar;
	fill_header(user_data);
	fill_entries(user_data);
}

static void
on_topic_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkRoomInfo *info = user_data;

	(void)button;
	if (info->sidebar != NULL)
		lattice_gtk_room_settings_show(info->backend, lattice_room_sidebar_get_room_id(info->sidebar));
}

static void
on_favourite(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkRoomInfo *info = user_data;
	g_autoptr(GError) error = NULL;

	(void)pspec;
	if (info->quiet || info->sidebar == NULL)
		return;
	if (!lattice_room_sidebar_set_favourite(info->sidebar, adw_switch_row_get_active(ADW_SWITCH_ROW(object)), &error))
		lattice_gtk_toast(info->backend, error->message);
}

/* ── pages ───────────────────────────────────────────────────────────── */

static AdwNavigationPage *
page_new(
	const gchar *title,
	GtkWidget   *content
){
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	AdwNavigationPage *page;

	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), content);
	page = adw_navigation_page_new(toolbar, title);
	return page;
}

static GtkWidget *
scrolled(
	GtkWidget *child
){
	GtkWidget *scroller = gtk_scrolled_window_new();

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), child);
	gtk_widget_set_vexpand(scroller, TRUE);
	return scroller;
}

/* the members, as rows of name, user id and power */
static void
on_member_setup(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *avatar = adw_avatar_new(32, NULL, TRUE);

	(void)factory;
	(void)user_data;
	gtk_widget_set_margin_top(row, 4);
	gtk_widget_set_margin_bottom(row, 4);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(text), text_label(NULL, NULL, FALSE));
	gtk_box_append(GTK_BOX(text), text_label(NULL, "dim-label", FALSE));
	gtk_box_append(GTK_BOX(row), avatar);
	gtk_box_append(GTK_BOX(row), text);
	gtk_box_append(GTK_BOX(row), text_label(NULL, "lattice-widget-badge", FALSE));
	gtk_list_item_set_child(item, row);
}

static void
on_member_bind(
	GtkSignalListItemFactory *factory,
	GtkListItem              *item,
	gpointer                  user_data
){
	LatticeGtkRoomInfo *info = user_data;
	LatticeMember *member = gtk_list_item_get_item(item);
	GtkWidget *row = gtk_list_item_get_child(item);
	GtkWidget *avatar = gtk_widget_get_first_child(row);
	GtkWidget *text = gtk_widget_get_next_sibling(avatar);
	GtkWidget *power = gtk_widget_get_next_sibling(text);
	const gchar *name = lattice_member_get_display_name(member);
	gint level = lattice_member_get_power_level(member);

	(void)factory;
	gtk_label_set_text(GTK_LABEL(gtk_widget_get_first_child(text)),
	                   name != NULL && name[0] != '\0' ? name : lattice_member_get_user_id(member));
	{
		g_autofree gchar *presence = lattice_presence_describe(lattice_member_get_presence(member),
		                                                       lattice_member_get_status_message(member));
		g_autofree gchar *second = presence != NULL
		                           ? g_strdup_printf("%s \xc2\xb7 %s", lattice_member_get_user_id(member), presence)
		                           : g_strdup(lattice_member_get_user_id(member));

		gtk_label_set_text(GTK_LABEL(gtk_widget_get_last_child(text)), second);
	}
	adw_avatar_set_text(ADW_AVATAR(avatar), name != NULL ? name : lattice_member_get_user_id(member));
	if (lattice_member_get_avatar_mxc(member) != NULL)
		lattice_gtk_media_load_avatar(info->backend, avatar, lattice_member_get_avatar_mxc(member));
	/* a click on the picture opens it in the viewer (rows are recycled:
	 * one without a picture is plain again) */
	lattice_gtk_avatar_make_viewable(info->backend, avatar, lattice_member_get_avatar_mxc(member),
	                                 name != NULL && name[0] != '\0' ? name : lattice_member_get_user_id(member));
	gtk_label_set_text(GTK_LABEL(power), level >= 100 ? "admin" : level >= 50 ? "moderator" : "");
	gtk_widget_set_visible(power, level >= 50);
}

static AdwNavigationPage *
people_page(
	LatticeGtkRoomInfo *info,
	const gchar        *room_id
){
	GListModel *members = lattice_app_get_members(info->backend->app, room_id);
	g_autoptr(GtkListItemFactory) factory = gtk_signal_list_item_factory_new();
	GtkWidget *view;

	g_signal_connect(factory, "setup", G_CALLBACK(on_member_setup), info);
	g_signal_connect(factory, "bind", G_CALLBACK(on_member_bind), info);
	view = gtk_list_view_new(members != NULL ? GTK_SELECTION_MODEL(gtk_no_selection_new(g_object_ref(members))) : NULL,
	                         g_object_ref(factory));
	gtk_widget_add_css_class(view, "navigation-sidebar");
	return page_new("People", scrolled(view));
}

/* the pinned messages, one line each; a click opens the message */
static void
on_pinned_activate(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	LatticeGtkRoomInfo *info = user_data;
	const gchar *event_id = g_object_get_data(G_OBJECT(row), "lattice-event");

	(void)box;
	if (event_id != NULL && info->sidebar != NULL)
		lattice_gtk_query_jump(info->backend, lattice_room_sidebar_get_room_id(info->sidebar), event_id, 0);
}

static AdwNavigationPage *
pinned_page(
	LatticeGtkRoomInfo *info,
	const gchar        *room_id
){
	g_autoptr(LatticePinnedMessages) pinned = lattice_pinned_messages_new(info->backend->app, room_id);
	GListModel *items = lattice_pinned_messages_get_items(pinned);
	GtkWidget *box = gtk_list_box_new();
	guint n = g_list_model_get_n_items(items);
	guint i;

	gtk_widget_add_css_class(box, "boxed-list");
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(box), GTK_SELECTION_NONE);
	gtk_widget_set_valign(box, GTK_ALIGN_START);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 12);
	g_signal_connect(box, "row-activated", G_CALLBACK(on_pinned_activate), info);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(items, i);
		g_autofree gchar *line = lattice_pinned_messages_describe(item);
		GtkWidget *row = gtk_list_box_row_new();
		GtkWidget *label = text_label(line, NULL, TRUE);

		gtk_widget_set_margin_top(label, 8);
		gtk_widget_set_margin_bottom(label, 8);
		gtk_widget_set_margin_start(label, 8);
		gtk_widget_set_margin_end(label, 8);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), label);
		g_object_set_data_full(G_OBJECT(row), "lattice-event", g_strdup(lattice_timeline_item_get_event_id(item)),
		                       g_free);
		gtk_list_box_append(GTK_LIST_BOX(box), row);
	}
	if (n == 0)
	{
		GtkWidget *empty = adw_status_page_new();

		adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty), "view-pin-symbolic");
		adw_status_page_set_title(ADW_STATUS_PAGE(empty), lattice_pinned_messages_get_n_pinned(pinned) > 0
		                                                  ? "Loading pinned messages" : "No pinned messages");
		gtk_widget_add_css_class(empty, "compact");
		return page_new("Pinned messages", empty);
	}
	return page_new("Pinned messages", scrolled(box));
}

/* a page made of one widget for the room (files, polls, room widgets) */
static AdwNavigationPage *
widget_page(
	LatticeGtkRoomInfo          *info,
	LatticeRoomSidebarEntryKind  kind,
	const gchar                 *title
){
	g_autoptr(LatticeWidgetInstance) widget = lattice_room_sidebar_create_page_widget(info->sidebar, kind);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);
	if (widget != NULL)
		gtk_box_append(GTK_BOX(box), lattice_gtk_widget_card_new(info->backend, widget, LATTICE_GTK_WIDGET_PLACE_PAGE,
		                                                         NULL));
	return page_new(title, scrolled(box));
}

/* ── the entries ─────────────────────────────────────────────────────── */

/* A question about @room_id keeps the room itself: a notification may open
 * another one under it, or another account's. */
static void
dialog_keep_room(
	LatticeGtkBackend *self,
	AdwDialog         *dialog,
	const gchar       *room_id
){
	LatticeRoom *room = lattice_app_get_room(self->app, room_id);

	if (room != NULL)
		g_object_set_data_full(G_OBJECT(dialog), "lattice-room", g_object_ref(room), g_object_unref);
}

static void
on_room_action_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_invite_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	/* the room the dialog was opened for, not the one the pane is on now */
	LatticeGtkBackend *self = user_data;
	LatticeRoom *room = g_object_get_data(G_OBJECT(dialog), "lattice-room");
	GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	g_autofree gchar *who = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry))));

	if (g_strcmp0(response, "invite") != 0 || room == NULL || who[0] == '\0')
		return;
	lattice_room_invite_async(room, who, NULL, on_room_action_done, self);
	lattice_gtk_toast(self, "Inviting\xe2\x80\xa6");
}

static void
on_leave_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	LatticeRoom *room = g_object_get_data(G_OBJECT(dialog), "lattice-room");

	if (g_strcmp0(response, "leave") == 0 && room != NULL)
		lattice_room_leave_async(room, NULL, on_room_action_done, user_data);
}

/*
 * lattice_gtk_room_info_activate:
 *
 * What an entry does (a click, or its key in the normal state).
 */
void
lattice_gtk_room_info_activate(
	LatticeGtkBackend           *self,
	LatticeRoomSidebarEntryKind  kind
){
	LatticeGtkRoomInfo *info = self->room_info;
	LatticeRoomSidebarEntry *entry;
	const gchar *room_id;

	if (info == NULL)
		return;
	follow_room(info);
	if (info->sidebar == NULL)
		return;
	entry = lattice_room_sidebar_lookup_entry(info->sidebar, kind);
	if (entry == NULL || !lattice_room_sidebar_entry_get_sensitive(entry))
		return;
	room_id = lattice_room_sidebar_get_room_id(info->sidebar);
	switch (kind)
	{
	case LATTICE_ROOM_SIDEBAR_ENTRY_PEOPLE:
		adw_navigation_view_push(info->nav, people_page(info, room_id));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_PINNED:
		adw_navigation_view_push(info->nav, pinned_page(info, room_id));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_FILES:
		adw_navigation_view_push(info->nav, widget_page(info, kind, "Files"));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_POLLS:
		adw_navigation_view_push(info->nav, widget_page(info, kind, "Polls"));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXTENSIONS:
		adw_navigation_view_push(info->nav, widget_page(info, kind, "Extensions"));
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_THREADS:
		lattice_app_refresh_threads(self->app, room_id);
		lattice_gtk_threads_show_list(self);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SEARCH:
		lattice_gtk_run_command(self, "search-room");
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_COPY_LINK:
	{
		g_autofree gchar *link = lattice_room_sidebar_get_permalink(info->sidebar);

		if (link != NULL)
		{
			gdk_clipboard_set_text(gtk_widget_get_clipboard(self->window), link);
			lattice_gtk_toast(self, "Link copied");
		}
		break;
	}
	case LATTICE_ROOM_SIDEBAR_ENTRY_EXPORT:
		lattice_gtk_export_show(self, room_id);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_SETTINGS:
		lattice_gtk_room_settings_show(self, room_id);
		break;
	case LATTICE_ROOM_SIDEBAR_ENTRY_INVITE:
	{
		AdwDialog *dialog = adw_alert_dialog_new("Invite to this room", "Somebody you know, or a Matrix id: @name:server.");
		GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		GtkWidget *who = gtk_entry_new();
		LatticeRoom *room = lattice_app_get_room(self->app, room_id);

		gtk_entry_set_placeholder_text(GTK_ENTRY(who), "A name or @name:server");
		gtk_entry_set_activates_default(GTK_ENTRY(who), TRUE);
		gtk_accessible_update_property(GTK_ACCESSIBLE(who), GTK_ACCESSIBLE_PROPERTY_LABEL, "Name or Matrix id", -1);
		gtk_box_append(GTK_BOX(box), who);
		gtk_box_append(GTK_BOX(box), lattice_gtk_people_new(self, who, room != NULL ? lattice_room_get_members(room) : NULL,
		                                                    FALSE));
		adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "invite", "Invite", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "invite", ADW_RESPONSE_SUGGESTED);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "invite");
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		g_object_set_data(G_OBJECT(dialog), "lattice-entry", who);
		dialog_keep_room(self, dialog, room_id);
		g_signal_connect(dialog, "response", G_CALLBACK(on_invite_response), self);
		adw_dialog_present(dialog, self->window);
		break;
	}
	case LATTICE_ROOM_SIDEBAR_ENTRY_LEAVE:
	{
		g_autofree gchar *body = g_strdup_printf("You leave %s. To come back you may need a new invitation.",
		                                         lattice_room_sidebar_get_name(info->sidebar));
		AdwDialog *dialog = adw_alert_dialog_new("Leave this room?", body);

		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "leave", "Leave", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "leave", ADW_RESPONSE_DESTRUCTIVE);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
		dialog_keep_room(self, dialog, room_id);
		g_signal_connect(dialog, "response", G_CALLBACK(on_leave_response), self);
		adw_dialog_present(dialog, self->window);
		break;
	}
	default:
		break;
	}
}

static void
on_entry_activated(
	GtkListBox    *box,
	GtkListBoxRow *row,
	gpointer       user_data
){
	LatticeGtkRoomInfo *info = user_data;

	(void)box;
	lattice_gtk_room_info_activate(info->backend,
	                               (LatticeRoomSidebarEntryKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row),
	                                                                                              "lattice-kind")));
}

/* one entry as a row: icon, label, count */
static GtkWidget *
entry_row(
	LatticeRoomSidebarEntry *entry
){
	GtkWidget *row = gtk_list_box_row_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *label = text_label(lattice_room_sidebar_entry_get_label(entry), NULL, FALSE);

	gtk_widget_set_margin_top(box, 8);
	gtk_widget_set_margin_bottom(box, 8);
	gtk_widget_set_margin_start(box, 6);
	gtk_widget_set_margin_end(box, 6);
	gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(lattice_room_sidebar_entry_get_icon(entry)));
	gtk_widget_set_hexpand(label, TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(box), label);
	if (lattice_room_sidebar_entry_get_count(entry) >= 0)
	{
		g_autofree gchar *count = g_strdup_printf("%d", lattice_room_sidebar_entry_get_count(entry));

		gtk_box_append(GTK_BOX(box), text_label(count, "dim-label", FALSE));
	}
	if (lattice_room_sidebar_entry_get_destructive(entry))
		gtk_widget_add_css_class(row, "error");
	gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
	gtk_widget_set_sensitive(row, lattice_room_sidebar_entry_get_sensitive(entry));
	gtk_accessible_update_property(GTK_ACCESSIBLE(row), GTK_ACCESSIBLE_PROPERTY_LABEL,
	                               lattice_room_sidebar_entry_get_label(entry), -1);
	g_object_set_data(G_OBJECT(row), "lattice-kind", GINT_TO_POINTER(lattice_room_sidebar_entry_get_kind(entry)));
	return row;
}

/* the entries, one list per section */
static void
fill_entries(
	LatticeGtkRoomInfo *info
){
	GListModel *entries = lattice_room_sidebar_get_entries(info->sidebar);
	GtkWidget *child;
	GtkWidget *box = NULL;
	guint section = G_MAXUINT;
	guint n = g_list_model_get_n_items(entries);
	guint i;

	while ((child = gtk_widget_get_first_child(info->entries)) != NULL)
		gtk_box_remove(GTK_BOX(info->entries), child);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);

		if (box == NULL || lattice_room_sidebar_entry_get_section(entry) != section)
		{
			section = lattice_room_sidebar_entry_get_section(entry);
			box = gtk_list_box_new();
			gtk_widget_add_css_class(box, "boxed-list");
			gtk_list_box_set_selection_mode(GTK_LIST_BOX(box), GTK_SELECTION_NONE);
			g_signal_connect(box, "row-activated", G_CALLBACK(on_entry_activated), info);
			gtk_box_append(GTK_BOX(info->entries), box);
		}
		gtk_list_box_append(GTK_LIST_BOX(box), entry_row(entry));
	}
}

/* ── the room's widgets ──────────────────────────────────────────────── */

static void
fill_widgets(
	LatticeGtkRoomInfo *info
){
	GListModel *widgets = lattice_room_sidebar_get_widgets(info->sidebar);
	const gchar *room_id = lattice_room_sidebar_get_room_id(info->sidebar);
	GtkWidget *child;
	guint n = g_list_model_get_n_items(widgets);
	guint i;

	while ((child = gtk_widget_get_first_child(info->widgets)) != NULL)
		gtk_box_remove(GTK_BOX(info->widgets), child);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeWidgetInstance) w = g_list_model_get_item(widgets, i);

		gtk_box_append(GTK_BOX(info->widgets),
		               lattice_gtk_widget_card_new(info->backend, w, LATTICE_GTK_WIDGET_PLACE_SIDEBAR, room_id));
	}
}

static void
on_widgets_changed(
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
	fill_widgets(user_data);
}

static void
on_add_widget(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkRoomInfo *info = user_data;

	(void)button;
	if (info->sidebar != NULL)
		lattice_gtk_widget_add_show(info->backend, lattice_room_sidebar_get_room_id(info->sidebar));
}

static void
on_close(
	GtkButton *button,
	gpointer   user_data
){
	(void)button;
	lattice_gtk_threads_close(((LatticeGtkRoomInfo *)user_data)->backend);
}

/* The room the pane is for, once somebody looks (or runs one of its
 * entries): closed, it costs a room switch nothing. */
static void
follow_room(
	LatticeGtkRoomInfo *info
){
	g_autofree gchar *room_id = g_steal_pointer(&info->next_room);

	if (room_id == NULL)
		return;
	info->sidebar = lattice_room_sidebar_new(info->backend->app, room_id);
	info->changed_id = g_signal_connect(info->sidebar, "changed", G_CALLBACK(on_sidebar_changed), info);
	info->widgets_id = g_signal_connect(lattice_room_sidebar_get_widgets(info->sidebar), "items-changed",
	                                    G_CALLBACK(on_widgets_changed), info);
	fill_header(info);
	fill_entries(info);
	fill_widgets(info);
	gtk_stack_set_visible_child_name(GTK_STACK(info->stack), "room");
}

static void
on_nav_map(
	GtkWidget *nav,
	gpointer   user_data
){
	(void)nav;
	follow_room(user_data);
}

/*
 * lattice_gtk_room_info_new:
 *
 * The room info pane, empty until a room opens.
 */
GtkWidget *
lattice_gtk_room_info_new(
	LatticeGtkBackend *self
){
	LatticeGtkRoomInfo *info = g_new0(LatticeGtkRoomInfo, 1);
	GtkWidget *toolbar = adw_toolbar_view_new();
	GtkWidget *header = adw_header_bar_new();
	GtkWidget *close = gtk_button_new_from_icon_name("window-close-symbolic");
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	GtkWidget *favourites = gtk_list_box_new();
	GtkWidget *widgets_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *add = gtk_button_new_from_icon_name("list-add-symbolic");
	GtkWidget *heading = text_label("Widgets", "heading", FALSE);
	AdwNavigationPage *root;

	info->backend = self;
	self->room_info = info;

	/* the header: avatar, name, badges, topic */
	info->avatar = adw_avatar_new(96, NULL, TRUE);
	gtk_widget_set_halign(info->avatar, GTK_ALIGN_CENTER);
	info->name = text_label(NULL, "title-2", TRUE);
	gtk_label_set_justify(GTK_LABEL(info->name), GTK_JUSTIFY_CENTER);
	/* badges wrap onto more lines rather than widen the pane */
	info->badges = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(info->badges), 6);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(info->badges), 6);
	adw_wrap_box_set_justify(ADW_WRAP_BOX(info->badges), ADW_JUSTIFY_NONE);
	adw_wrap_box_set_align(ADW_WRAP_BOX(info->badges), 0.5f);
	info->topic = gtk_button_new_with_label("");
	gtk_widget_add_css_class(info->topic, "flat");
	gtk_widget_set_tooltip_text(info->topic, "Change the topic (room settings)");
	gtk_label_set_wrap(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(info->topic))), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(info->topic))), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_use_markup(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(info->topic))), FALSE);
	g_signal_connect(info->topic, "clicked", G_CALLBACK(on_topic_clicked), info);
	gtk_box_append(GTK_BOX(box), info->avatar);
	gtk_box_append(GTK_BOX(box), info->name);
	gtk_box_append(GTK_BOX(box), info->badges);
	gtk_box_append(GTK_BOX(box), info->topic);

	/* Favourite */
	gtk_widget_add_css_class(favourites, "boxed-list");
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(favourites), GTK_SELECTION_NONE);
	info->favourite = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(info->favourite), "Favourite");
	g_signal_connect(info->favourite, "notify::active", G_CALLBACK(on_favourite), info);
	gtk_list_box_append(GTK_LIST_BOX(favourites), info->favourite);
	gtk_box_append(GTK_BOX(box), favourites);

	/* the entries, then the widgets */
	info->entries = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_box_append(GTK_BOX(box), info->entries);
	gtk_widget_set_hexpand(heading, TRUE);
	gtk_label_set_xalign(GTK_LABEL(heading), 0.0f);
	gtk_box_append(GTK_BOX(widgets_head), heading);
	gtk_widget_add_css_class(add, "flat");
	gtk_widget_set_tooltip_text(add, "Add a widget to this room");
	g_signal_connect(add, "clicked", G_CALLBACK(on_add_widget), info);
	gtk_box_append(GTK_BOX(widgets_head), add);
	gtk_box_append(GTK_BOX(box), widgets_head);
	info->widgets = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	gtk_box_append(GTK_BOX(box), info->widgets);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 12);

	info->empty = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(info->empty), "dialog-information-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(info->empty), "No room open");
	gtk_widget_add_css_class(info->empty, "compact");
	info->stack = gtk_stack_new();
	gtk_stack_add_named(GTK_STACK(info->stack), scrolled(box), "room");
	gtk_stack_add_named(GTK_STACK(info->stack), info->empty, "none");
	gtk_stack_set_visible_child_name(GTK_STACK(info->stack), "none");

	adw_header_bar_set_show_end_title_buttons(ADW_HEADER_BAR(header), FALSE);
	adw_header_bar_set_show_start_title_buttons(ADW_HEADER_BAR(header), FALSE);
	gtk_widget_set_tooltip_text(close, "Close room info");
	g_signal_connect(close, "clicked", G_CALLBACK(on_close), info);
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), close);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), info->stack);
	root = adw_navigation_page_new(toolbar, "Room info");
	adw_navigation_page_set_tag(root, "info");
	info->nav = ADW_NAVIGATION_VIEW(adw_navigation_view_new());
	adw_navigation_view_add(info->nav, root);
	gtk_widget_add_css_class(GTK_WIDGET(info->nav), "lattice-room-info");
	g_signal_connect(info->nav, "map", G_CALLBACK(on_nav_map), info);
	return GTK_WIDGET(info->nav);
}

/*
 * lattice_gtk_room_info_room_changed:
 *
 * The conversation opened @room_id (or none): the pane shows it, back on
 * its first page; at once when the pane is on show, else when it is.
 */
void
lattice_gtk_room_info_room_changed(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	LatticeGtkRoomInfo *info = self->room_info;
	GtkWidget *child;

	if (info == NULL)
		return;
	if (info->next_room == NULL && info->sidebar != NULL &&
	    g_strcmp0(lattice_room_sidebar_get_room_id(info->sidebar), room_id) == 0)
		return;
	g_clear_pointer(&info->next_room, g_free);
	if (info->sidebar != NULL)
	{
		g_clear_signal_handler(&info->changed_id, info->sidebar);
		g_clear_signal_handler(&info->widgets_id, lattice_room_sidebar_get_widgets(info->sidebar));
		g_clear_object(&info->sidebar);
	}
	adw_navigation_view_pop_to_tag(info->nav, "info");
	info->next_room = g_strdup(room_id);
	if (room_id != NULL && gtk_widget_get_mapped(GTK_WIDGET(info->nav)))
	{
		follow_room(info);
		return;
	}
	while ((child = gtk_widget_get_first_child(info->widgets)) != NULL)
		gtk_box_remove(GTK_BOX(info->widgets), child);
	gtk_stack_set_visible_child_name(GTK_STACK(info->stack), "none");
}

/* Lets go of the open room's sidebar (the window closes). */
void
lattice_gtk_room_info_free(
	LatticeGtkBackend *self
){
	LatticeGtkRoomInfo *info = self->room_info;

	if (info == NULL)
		return;
	self->room_info = NULL;
	if (info->sidebar != NULL)
	{
		g_clear_signal_handler(&info->changed_id, info->sidebar);
		g_clear_signal_handler(&info->widgets_id, lattice_room_sidebar_get_widgets(info->sidebar));
		g_clear_object(&info->sidebar);
	}
	g_free(info->next_room);
	g_free(info);
}

/*
 * lattice_gtk_room_info_entry_for_key:
 *
 * The entry an entry key picks (the library's keys: p People, t Threads,
 * ...), or -1.
 */
gint
lattice_gtk_room_info_entry_for_key(
	LatticeGtkBackend *self,
	const gchar       *key
){
	LatticeGtkRoomInfo *info = self->room_info;
	GListModel *entries;
	guint n;
	guint i;

	if (info == NULL || key == NULL)
		return -1;
	follow_room(info);
	if (info->sidebar == NULL)
		return -1;
	entries = lattice_room_sidebar_get_entries(info->sidebar);
	n = g_list_model_get_n_items(entries);
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomSidebarEntry) entry = g_list_model_get_item(entries, i);

		if (g_strcmp0(lattice_room_sidebar_entry_get_key(entry), key) == 0)
			return (gint)lattice_room_sidebar_entry_get_kind(entry);
	}
	return -1;
}
