/* lattice-gtk-sidebar.c - the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A GtkListView over LatticeRoomListModel: the model orders (favourites,
 * activity, low priority), filters (the search entry calls
 * lattice_room_list_model_set_filter_text()) and reports exact
 * items-changed; this file draws a row per room:
 *
 *   [avatar]  Name                    🔒  12:04
 *             Alice: last message…          (3)
 *
 * with the name bold while there is something unread, a red pill for
 * mentions and an "Invite" tag for invitations.  Choosing a row opens the
 * room (::notify::selected, which arrow keys drive as well); the
 * selection is put back on the open room after the list reorders.
 */

#include "lattice-gtk-private.h"

/* The widgets of one row, kept on the row so bind only fills them. */
typedef struct
{
	GtkWidget *row;
	GtkWidget *avatar;
	GtkWidget *name;
	GtkWidget *lock;
	GtkWidget *dm;
	GtkWidget *call;
	GtkWidget *time;
	GtkWidget *preview;
	GtkWidget *badge;
	GtkWidget *ai_mark;   /* AI triage: "reply?" / "spam?" */
	GtkWidget *presence;  /* a direct chat partner's dot on the avatar */
} RoomRow;

/* ── "Mark as read" menus (room rows, the space rail) ───────────────── */

/* what a menu marks: one room, or every room of a space (NULL: all) */
#define READ_MENU_ROOM  (1)
#define READ_MENU_SPACE (2)

/* Removes a closed menu from its anchor (once its click is handled). */
static gboolean
read_menu_unparent(
	gpointer user_data
){
	gtk_widget_unparent(GTK_WIDGET(user_data));
	return G_SOURCE_REMOVE;
}

static void
on_read_menu_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	(void)user_data;
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, read_menu_unparent, g_object_ref(popover), g_object_unref);
}

static void
on_read_menu_activate(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *anchor = g_object_get_data(G_OBJECT(button), "lattice-anchor");
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	gint mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(anchor), "lattice-read-menu"));

	if (mode == READ_MENU_ROOM)
	{
		const gchar *room_id = g_object_get_data(G_OBJECT(anchor), "lattice-room-id");

		if (room_id != NULL)
			lattice_app_mark_read(self->app, room_id);
	}
	else
	{
		guint n = lattice_app_mark_all_read(self->app, g_object_get_data(G_OBJECT(anchor), "lattice-space-id"));
		g_autofree gchar *line = (n == 1) ? g_strdup("Marked 1 room as read")
		                         : n == 0 ? g_strdup("Nothing was unread")
		                                  : g_strdup_printf("Marked %u rooms as read", n);

		lattice_gtk_toast(self, line);
	}
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
}

/* "Open in new pane": the room beside the focused one. */
static void
on_open_in_pane(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *anchor = g_object_get_data(G_OBJECT(button), "lattice-anchor");
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	g_autofree gchar *room_id = g_strdup(g_object_get_data(G_OBJECT(anchor), "lattice-room-id"));

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	if (room_id != NULL)
		lattice_gtk_tiles_open(self, room_id, self->chat);
}

static void
on_menu_picture(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(button), "lattice-id"));

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	lattice_gtk_room_avatar_choose(user_data, id);
}

static void
on_menu_settings(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(button), "lattice-id"));

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	lattice_gtk_room_settings_show(user_data, id);
}

/* "Change picture…" and the settings of a space or a room. */
static void
settings_menu_fill(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *id,
	gboolean           space
){
	LatticeRoom *room = lattice_app_get_room(self->app, id);
	guint i;

	if (room == NULL)
		return;
	for (i = 0; i < 2; i++)
	{
		GtkWidget *button;

		/* offered while what the user may do is still on its way: the
		 * library refuses the rest */
		if (i == 0 && lattice_room_get_ready(room) && !lattice_room_can(room, LATTICE_ROOM_PERMISSION_SET_AVATAR))
			continue;
		button = gtk_button_new_with_label(i == 0 ? "Change picture\xe2\x80\xa6"
		                                   : space ? "Space settings\xe2\x80\xa6" : "Room settings\xe2\x80\xa6");
		gtk_widget_add_css_class(button, "flat");
		if (GTK_IS_LABEL(gtk_button_get_child(GTK_BUTTON(button))))
			gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), 0.0f);
		g_object_set_data_full(G_OBJECT(button), "lattice-id", g_strdup(id), g_free);
		g_signal_connect(button, "clicked", i == 0 ? G_CALLBACK(on_menu_picture) : G_CALLBACK(on_menu_settings), self);
		gtk_box_append(GTK_BOX(box), button);
	}
}

/* A smart folder's menu item: its command, for the folder's id. */
static void
on_folder_menu_activate(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	const gchar *line = g_object_get_data(G_OBJECT(button), "lattice-command");

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
	if (self->commands == NULL)
		return;
	/* Open goes straight to the folder (its id may read as a /folder verb) */
	if (g_object_get_data(G_OBJECT(button), "lattice-folder-open") != NULL)
		lattice_commands_open_smart_folder(self->commands, g_object_get_data(G_OBJECT(button), "lattice-folder-open"));
	else if (line != NULL)
		lattice_gtk_run_command(self, line);
}

/*
 * folder_menu_fill:
 *
 * A smart folder's row has no room actions: mark it seen, watch it,
 * edit or delete it (the library's commands, so the minibuffer asks
 * the rest).
 */
static void
folder_menu_fill(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *id
){
	static const struct
	{
		const gchar *label;
		const gchar *command;
	} items[] = {
		{ "Open", "smart-folder" },
		{ "Watch\xe2\x80\xa6", "smart-folder-watch" },
		{ "Edit\xe2\x80\xa6", "smart-folder-edit" },
		{ "Delete\xe2\x80\xa6", "smart-folder-delete" },
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(items); i++)
	{
		GtkWidget *button = gtk_button_new_with_label(items[i].label);

		gtk_widget_add_css_class(button, "flat");
		if (GTK_IS_LABEL(gtk_button_get_child(GTK_BUTTON(button))))
			gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), 0.0f);
		if (strcmp(items[i].command, "smart-folder") == 0)
			g_object_set_data_full(G_OBJECT(button), "lattice-folder-open", g_strdup(id), g_free);
		else
			g_object_set_data_full(G_OBJECT(button), "lattice-command", g_strconcat(items[i].command, " ", id, NULL),
			                       g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_folder_menu_activate), self);
		gtk_box_append(GTK_BOX(box), button);
	}
}

/* Right-click (or a long press): the menu, at the pointer. */
static void
read_menu_show(
	LatticeGtkBackend *self,
	GtkWidget         *anchor,
	gdouble            x,
	gdouble            y
){
	GtkWidget *popover;
	GtkWidget *button;
	GtkWidget *box;
	gint mode = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(anchor), "lattice-read-menu"));
	GdkRectangle at = { (gint)x, (gint)y, 1, 1 };

	if (mode == READ_MENU_ROOM && g_object_get_data(G_OBJECT(anchor), "lattice-room-id") == NULL)
		return;
	popover = gtk_popover_new();
	gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &at);
	gtk_widget_add_css_class(popover, "menu");
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	if (mode == READ_MENU_ROOM &&
	    g_str_has_prefix(g_object_get_data(G_OBJECT(anchor), "lattice-room-id"), LATTICE_SMART_FOLDER_ID_PREFIX))
	{
		folder_menu_fill(self, box, (const gchar *)g_object_get_data(G_OBJECT(anchor), "lattice-room-id") +
		                            strlen(LATTICE_SMART_FOLDER_ID_PREFIX));
		gtk_popover_set_child(GTK_POPOVER(popover), lattice_gtk_touch_menu_child(self->window, box));
		gtk_widget_set_parent(popover, anchor);
		g_signal_connect(popover, "closed", G_CALLBACK(on_read_menu_closed), NULL);
		gtk_popover_popup(GTK_POPOVER(popover));
		return;
	}
	button = gtk_button_new_with_label(mode == READ_MENU_ROOM ? "Mark as read" : "Mark all as read");
	gtk_widget_add_css_class(button, "flat");
	if (GTK_IS_LABEL(gtk_button_get_child(GTK_BUTTON(button))))
		gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), 0.0f);
	g_object_set_data(G_OBJECT(button), "lattice-anchor", anchor);
	g_signal_connect(button, "clicked", G_CALLBACK(on_read_menu_activate), self);
	gtk_box_append(GTK_BOX(box), button);
	/* a space's or a room's menu mutes it on this device */
	if (mode != READ_MENU_ROOM && g_object_get_data(G_OBJECT(anchor), "lattice-space-id") != NULL)
		gtk_box_append(GTK_BOX(box), lattice_gtk_spaces_mute_item(self, g_object_get_data(G_OBJECT(anchor),
		                                                                                 "lattice-space-id"), TRUE));
	else if (mode == READ_MENU_ROOM)
		gtk_box_append(GTK_BOX(box), lattice_gtk_spaces_mute_item(self, g_object_get_data(G_OBJECT(anchor),
		                                                                                 "lattice-room-id"), FALSE));
	{
		const gchar *id = g_object_get_data(G_OBJECT(anchor), mode == READ_MENU_ROOM ? "lattice-room-id"
		                                                                              : "lattice-space-id");

		if (id != NULL)
			settings_menu_fill(self, box, id, mode != READ_MENU_ROOM);
	}
	/* a room's menu opens it beside the others (lattice-gtk-tiles.c) and
	 * moves it between groups (lattice-gtk-room-groups.c) */
	if (mode == READ_MENU_ROOM)
	{
		GtkWidget *open = gtk_button_new_with_label("Open in new pane");

		gtk_widget_add_css_class(open, "flat");
		if (GTK_IS_LABEL(gtk_button_get_child(GTK_BUTTON(open))))
			gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(open))), 0.0f);
		g_object_set_data(G_OBJECT(open), "lattice-anchor", anchor);
		g_signal_connect(open, "clicked", G_CALLBACK(on_open_in_pane), self);
		/* a phone held upright has no width for two */
		gtk_widget_set_visible(open, !lattice_gtk_is_touch() || !adw_overlay_split_view_get_collapsed(self->split));
		gtk_box_append(GTK_BOX(box), open);
		lattice_gtk_room_groups_fill_room_menu(self, box, g_object_get_data(G_OBJECT(anchor), "lattice-room-id"));
		lattice_gtk_spaces_fill_room_menu(self, box, g_object_get_data(G_OBJECT(anchor), "lattice-room-id"));
	}
	gtk_popover_set_child(GTK_POPOVER(popover), lattice_gtk_touch_menu_child(self->window, box));
	gtk_widget_set_parent(popover, anchor);
	g_signal_connect(popover, "closed", G_CALLBACK(on_read_menu_closed), NULL);
	gtk_popover_popup(GTK_POPOVER(popover));
}

static void
on_read_menu_click(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	read_menu_show(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)), x, y);
}

static void
on_read_menu_long_press(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	/* claimed: letting go does not open the room as well */
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	read_menu_show(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)), x, y);
}

/**
 * lattice_gtk_add_read_menu:
 * @self: the backend
 * @widget: a room row or a rail button
 * @space: %TRUE for a rail button ("Mark all as read" of the space in its
 *   "lattice-space-id" data, %NULL for every room), %FALSE for a room row
 *   ("Mark as read" of the room in its "lattice-room-id" data)
 *
 * Right-click and long-press menus that mark rooms read through the
 * library (lattice_app_mark_read(), lattice_app_mark_all_read()).
 */
void
lattice_gtk_add_read_menu(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	gboolean           space
){
	GtkGesture *click = gtk_gesture_click_new();
	GtkGesture *press = gtk_gesture_long_press_new();

	g_object_set_data(G_OBJECT(widget), "lattice-read-menu",
	                  GINT_TO_POINTER(space ? READ_MENU_SPACE : READ_MENU_ROOM));
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
	g_signal_connect(click, "pressed", G_CALLBACK(on_read_menu_click), self);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(click));
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(press), TRUE);
	g_signal_connect(press, "pressed", G_CALLBACK(on_read_menu_long_press), self);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(press));
}

static void on_row_tapped(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y, gpointer user_data);

static void
on_setup(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	RoomRow *r;
	GtkWidget *text;
	GtkWidget *top;
	GtkWidget *bottom;

	(void)factory;
	r = g_new0(RoomRow, 1);
	r->row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(r->row, "lattice-room-row");
	r->avatar = adw_avatar_new(40, NULL, TRUE);
	/* a direct chat's presence: a dot on the avatar's corner */
	{
		GtkWidget *overlay = gtk_overlay_new();

		gtk_overlay_set_child(GTK_OVERLAY(overlay), r->avatar);
		r->presence = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
		gtk_widget_add_css_class(r->presence, "lattice-presence-dot");
		gtk_widget_set_halign(r->presence, GTK_ALIGN_END);
		gtk_widget_set_valign(r->presence, GTK_ALIGN_END);
		gtk_widget_set_visible(r->presence, FALSE);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), r->presence);
		gtk_box_append(GTK_BOX(r->row), overlay);
	}

	text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	r->name = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(r->name), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(r->name), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(r->name, TRUE);
	gtk_widget_add_css_class(r->name, "lattice-room-name");
	gtk_box_append(GTK_BOX(top), r->name);
	r->dm = gtk_image_new_from_icon_name("avatar-default-symbolic");
	gtk_widget_add_css_class(r->dm, "lattice-room-icon");
	gtk_widget_set_tooltip_text(r->dm, "Direct message");
	gtk_box_append(GTK_BOX(top), r->dm);
	r->lock = gtk_image_new_from_icon_name("channel-secure-symbolic");
	gtk_widget_add_css_class(r->lock, "lattice-room-icon");
	gtk_widget_set_tooltip_text(r->lock, "End-to-end encrypted");
	gtk_box_append(GTK_BOX(top), r->lock);
	r->call = gtk_image_new_from_icon_name("call-start-symbolic");
	gtk_widget_add_css_class(r->call, "lattice-room-call");
	gtk_widget_set_tooltip_text(r->call, "Call in progress");
	gtk_box_append(GTK_BOX(top), r->call);
	r->time = gtk_label_new(NULL);
	gtk_widget_add_css_class(r->time, "lattice-room-time");
	gtk_box_append(GTK_BOX(top), r->time);
	gtk_box_append(GTK_BOX(text), top);

	bottom = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	r->preview = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(r->preview), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(r->preview), PANGO_ELLIPSIZE_END);
	gtk_label_set_single_line_mode(GTK_LABEL(r->preview), TRUE);
	gtk_widget_set_hexpand(r->preview, TRUE);
	gtk_widget_add_css_class(r->preview, "lattice-room-preview");
	gtk_box_append(GTK_BOX(bottom), r->preview);
	r->ai_mark = gtk_label_new(NULL);
	gtk_widget_set_valign(r->ai_mark, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(r->ai_mark, "lattice-ai-mark");
	gtk_widget_set_visible(r->ai_mark, FALSE);
	gtk_box_append(GTK_BOX(bottom), r->ai_mark);
	r->badge = gtk_label_new(NULL);
	gtk_widget_set_valign(r->badge, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(bottom), r->badge);
	gtk_box_append(GTK_BOX(text), bottom);
	gtk_box_append(GTK_BOX(r->row), text);

	g_object_set_data_full(G_OBJECT(r->row), "lattice-room-row", r, g_free);
	/* right-click: "Mark as read" (the room id is set when bound) */
	lattice_gtk_add_read_menu(user_data, r->row, FALSE);
	{
		GtkGesture *tap = gtk_gesture_click_new();

		gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(tap), TRUE);
		g_signal_connect(tap, "released", G_CALLBACK(on_row_tapped), user_data);
		gtk_widget_add_controller(r->row, GTK_EVENT_CONTROLLER(tap));
	}
	/* drag it to another group, or drop a room on it (its group) */
	lattice_gtk_room_groups_add_row_dnd(user_data, r->row);
	gtk_list_item_set_child(GTK_LIST_ITEM(object), r->row);
}

static void
on_unbind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkWidget *row;

	(void)factory;
	(void)user_data;
	row = gtk_list_item_get_child(GTK_LIST_ITEM(object));
	if (row != NULL)
		lattice_gtk_row_unfollow(row);
}

/*
 * on_bind:
 *
 * Fills a row from the room.  Every string is the model's plain,
 * control-stripped text, set with gtk_label_set_text() (never markup).
 */
static void
on_bind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	LatticeGtkBackend *self;
	LatticeRoomListItem *room;
	RoomRow *r;
	LatticeRoomFlags flags;
	LatticeTrustLevel trust;
	guint unread;
	guint highlight;
	g_autofree gchar *when = NULL;
	g_autofree gchar *format = NULL;
	const gchar *preview;

	(void)factory;
	self = user_data;
	room = gtk_list_item_get_item(GTK_LIST_ITEM(object));
	r = g_object_get_data(G_OBJECT(gtk_list_item_get_child(GTK_LIST_ITEM(object))), "lattice-room-row");
	/* what the row's "Mark as read" marks */
	g_object_set_data_full(G_OBJECT(r->row), "lattice-room-id", g_strdup(lattice_room_list_item_get_room_id(room)),
	                       g_free);
	/* unread counts and the preview change in place: follow the room */
	lattice_gtk_row_follow(GTK_LIST_ITEM(object), gtk_list_item_get_child(GTK_LIST_ITEM(object)), room, on_bind,
	                       user_data);
	flags = lattice_room_list_item_get_flags(room);
	unread = lattice_room_list_item_get_unread_count(room);
	highlight = lattice_room_list_item_get_highlight_count(room);

	/* the avatar at the zoom (lattice-gtk-zoom.c) */
	adw_avatar_set_size(ADW_AVATAR(r->avatar), lattice_gtk_zoom_px(self, 40));
	adw_avatar_set_text(ADW_AVATAR(r->avatar), lattice_room_list_item_get_name(room));
	adw_avatar_set_custom_image(ADW_AVATAR(r->avatar), NULL);
	g_object_set_data(G_OBJECT(r->avatar), "lattice-media-key", NULL);
	lattice_gtk_media_load_avatar(self, r->avatar, lattice_room_list_item_get_avatar_mxc(room));
	gtk_label_set_text(GTK_LABEL(r->name), lattice_room_list_item_get_name(room));
	/* the shield of the conversation's header, but not its amber: most
	 * rooms hold somebody unverified, and the list would be full of it */
	trust = lattice_room_flags_get_trust(flags);
	lattice_gtk_shield_update(r->lock, trust);
	if (trust == LATTICE_TRUST_LEVEL_UNVERIFIED)
	{
		gtk_widget_remove_css_class(r->lock, "lattice-shield-unverified");
		gtk_widget_add_css_class(r->lock, "lattice-room-icon");
	}
	else
		gtk_widget_remove_css_class(r->lock, "lattice-room-icon");
	gtk_widget_set_visible(r->dm, (flags & LATTICE_ROOM_FLAGS_DM) != 0);
	gtk_widget_set_visible(r->call, (flags & LATTICE_ROOM_FLAGS_CALL) != 0);
	/* a smart folder's row: no room behind it */
	if (flags & LATTICE_ROOM_FLAGS_SMART_FOLDER)
		gtk_widget_add_css_class(r->row, "lattice-smart-folder");
	else
		gtk_widget_remove_css_class(r->row, "lattice-smart-folder");

	format = lattice_config_get_string(lattice_app_get_config(self->app), "ui.time_format");
	when = lattice_text_activity_label(lattice_room_list_item_get_last_activity(room), 0,
	                                   lattice_time_format_from_string(format));
	gtk_label_set_text(GTK_LABEL(r->time), when);

	preview = lattice_room_list_item_get_last_message(room);
	if (preview == NULL)
		preview = lattice_room_list_item_get_topic(room);
	gtk_label_set_text(GTK_LABEL(r->preview), preview != NULL ? preview : "");

	/* the other person of a direct chat: online (green) or away (amber) */
	{
		LatticePresence presence = lattice_room_list_item_get_presence(room);
		const gchar *status = lattice_room_list_item_get_status_message(room);
		g_autofree gchar *tip = NULL;

		gtk_widget_remove_css_class(r->presence, "online");
		gtk_widget_remove_css_class(r->presence, "away");
		gtk_widget_set_visible(r->presence, presence == LATTICE_PRESENCE_ONLINE ||
		                                    presence == LATTICE_PRESENCE_UNAVAILABLE);
		gtk_widget_add_css_class(r->presence, presence == LATTICE_PRESENCE_ONLINE ? "online" : "away");
		tip = g_strdup_printf("%s%s%s", presence == LATTICE_PRESENCE_ONLINE ? "Online" : "Away",
		                      status != NULL ? " \xe2\x80\x94 " : "", status != NULL ? status : "");
		gtk_widget_set_tooltip_text(r->presence, tip);
	}

	/* AI triage's guess about the latest notified message, until it is read */
	{
		const gchar *mark = lattice_room_list_item_get_ai_mark(room);
		gboolean spam = mark != NULL && strstr(mark, "spam") != NULL;
		gboolean reply = mark != NULL && strstr(mark, "reply") != NULL;

		gtk_widget_set_visible(r->ai_mark, spam || reply);
		gtk_widget_remove_css_class(r->ai_mark, "spam");
		if (spam)
		{
			gtk_label_set_text(GTK_LABEL(r->ai_mark), "spam?");
			gtk_widget_add_css_class(r->ai_mark, "spam");
			gtk_widget_set_tooltip_text(r->ai_mark, "AI triage: the latest message looks like spam or a scam");
		}
		else if (reply)
		{
			gtk_label_set_text(GTK_LABEL(r->ai_mark), "reply?");
			gtk_widget_set_tooltip_text(r->ai_mark, "AI triage: the latest message seems to need your reply");
		}
	}

	/* the pill: mentions first (red), then unread; a dot for what is unread
	 * but does not notify; invitations get a tag */
	gtk_widget_remove_css_class(r->badge, "lattice-unread-badge");
	gtk_widget_remove_css_class(r->badge, "lattice-unread-dot");
	gtk_widget_set_tooltip_text(r->badge, NULL);
	gtk_widget_remove_css_class(r->badge, "lattice-invite-badge");
	gtk_widget_remove_css_class(r->badge, "highlight");
	gtk_widget_remove_css_class(r->row, "unread");
	gtk_widget_remove_css_class(r->row, "invite");
	gtk_widget_set_visible(r->badge, TRUE);
	if ((flags & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		gtk_label_set_text(GTK_LABEL(r->badge), "Invite");
		gtk_widget_add_css_class(r->badge, "lattice-invite-badge");
		gtk_widget_add_css_class(r->row, "invite");
	}
	else if (unread > 0 || highlight > 0)
	{
		g_autofree gchar *count = NULL;
		guint shown = (highlight > 0) ? highlight : unread;

		count = (shown > 99) ? g_strdup("99+") : g_strdup_printf("%u", shown);
		gtk_label_set_text(GTK_LABEL(r->badge), count);
		gtk_widget_add_css_class(r->badge, "lattice-unread-badge");
		if (highlight > 0)
			gtk_widget_add_css_class(r->badge, "highlight");
		gtk_widget_add_css_class(r->row, "unread");
	}
	else if (lattice_room_list_item_get_unread(room))
	{
		gtk_label_set_text(GTK_LABEL(r->badge), "");
		gtk_widget_add_css_class(r->badge, "lattice-unread-dot");
		gtk_widget_set_tooltip_text(r->badge, "Unread messages");
		gtk_widget_add_css_class(r->row, "unread");
	}
	else
		gtk_widget_set_visible(r->badge, FALSE);
}

/* ── selection ───────────────────────────────────────────────────────── */

static gboolean
reselect_open_room_idle(
	gpointer user_data
){
	lattice_gtk_sidebar_follow_open_room(user_data);
	return G_SOURCE_REMOVE;
}

static void
on_selected(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeGtkBackend *self;
	LatticeRoomListItem *room;

	(void)pspec;
	self = user_data;
	room = gtk_single_selection_get_selected_item(GTK_SINGLE_SELECTION(object));
	if (room == NULL)
		return;
	/* a smart folder opens in the query pane (the library marks it seen);
	 * the selection goes back to the open room, so the folder can be
	 * chosen again */
	if (lattice_room_list_item_get_smart_folder_id(room) != NULL)
	{
		if (self->commands != NULL)
			lattice_commands_open_smart_folder(self->commands, lattice_room_list_item_get_smart_folder_id(room));
		g_idle_add(reselect_open_room_idle, self);
		return;
	}
	lattice_gtk_chat_open_room(self->chat, lattice_room_list_item_get_room_id(room));
	if (adw_overlay_split_view_get_collapsed(self->split))
		adw_overlay_split_view_set_show_sidebar(self->split, FALSE);
}

/*
 * room_chosen_idle:
 *
 * A room was chosen in the list, once the selection has opened it (an
 * idle: the click or Enter selects first).  Its composer takes the
 * keyboard; and where the list covers the conversation it makes way, for
 * the room that was open already too: nothing was selected then, so
 * on_selected() did not do it.
 */
static gboolean
room_chosen_idle(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;

	if (self->chat == NULL || self->chat->room_id == NULL || self->closing)
		return G_SOURCE_REMOVE;
	if (adw_overlay_split_view_get_collapsed(self->split))
		adw_overlay_split_view_set_show_sidebar(self->split, FALSE);
	lattice_gtk_composer_focus(self->chat);
	return G_SOURCE_REMOVE;
}

/* The same for a finger, on the row's own tap: a touch that ends on a row
 * may have been a scroll. */
static void
on_row_tapped(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));

	(void)n_press;
	(void)x;
	(void)y;
	/* another room: on_selected() */
	if (self->chat != NULL &&
	    g_strcmp0(g_object_get_data(G_OBJECT(row), "lattice-room-id"), self->chat->room_id) == 0)
		g_idle_add(room_chosen_idle, self);
}

/* Whether @widget is part of a room's row (lattice-room-row): itself or
 * an ancestor, or the list's row widget whose child it is (a click in
 * the row's padding). */
static gboolean
is_room_row(
	GtkWidget *widget
){
	GtkWidget *w;

	for (w = widget; w != NULL; w = gtk_widget_get_parent(w))
		if (gtk_widget_has_css_class(w, "lattice-room-row"))
			return TRUE;
	return widget != NULL && gtk_widget_get_first_child(widget) != NULL &&
	       gtk_widget_has_css_class(gtk_widget_get_first_child(widget), "lattice-room-row");
}

/*
 * on_room_list_event:
 *
 * A room chosen with the pointer (the primary button released on a
 * room's row, the open one included): type at once, without reaching
 * for the composer.  A group header, or anything else, leaves the
 * focus.  The event goes on to the list either way.
 */
static gboolean
on_room_list_event(
	GtkEventControllerLegacy *controller,
	GdkEvent                 *event,
	gpointer                  user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
	GtkNative *native;
	graphene_point_t at;
	graphene_point_t in_view;
	gdouble x;
	gdouble y;
	gdouble nx;
	gdouble ny;

	if (gdk_event_get_event_type(event) != GDK_BUTTON_RELEASE ||
	    gdk_button_event_get_button(event) != GDK_BUTTON_PRIMARY || !gdk_event_get_position(event, &x, &y))
		return FALSE;
	/* the event's surface position, in the list's coordinates */
	native = gtk_widget_get_native(view);
	if (native == NULL)
		return FALSE;
	gtk_native_get_surface_transform(native, &nx, &ny);
	at = GRAPHENE_POINT_INIT((float)(x - nx), (float)(y - ny));
	if (!gtk_widget_compute_point(GTK_WIDGET(native), view, &at, &in_view))
		return FALSE;
	if (is_room_row(gtk_widget_pick(view, in_view.x, in_view.y, GTK_PICK_DEFAULT)))
		g_idle_add(room_chosen_idle, self);
	return FALSE;
}

/* Enter on a room in the list: the same. */
static void
on_room_activated(
	GtkListView *view,
	guint        position,
	gpointer     user_data
){
	(void)view;
	(void)position;
	g_idle_add(room_chosen_idle, user_data);
}

/*
 * on_rooms_changed:
 *
 * A room moved (new activity) or the filter changed: keep the open room
 * selected wherever it went, without reopening it.
 */
static void rooms_hold_top(LatticeGtkBackend *self);

/*
 * lattice_gtk_sidebar_update_empty:
 *
 * What stands where the rooms would be: nothing matches the search, the
 * accounts are being opened (and Android asks for the fingerprint), there
 * is no room, nobody is signed in, or the chosen space is empty.
 */
void
lattice_gtk_sidebar_update_empty(
	LatticeGtkBackend *self
){
	const gchar *title = "No rooms yet";
	const gchar *text = "Rooms you join or create are listed here";

	if (self->room_empty == NULL)
		return;
	if (*gtk_editable_get_text(GTK_EDITABLE(self->room_search)) != '\0')
	{
		title = "No room found";
		text = "Nothing here matches the search";
	}
	else if (self->accounts_loading)
	{
		title = "Opening your accounts\xe2\x80\xa6";
		text = "";
	}
	else if (!lattice_app_get_demo(self->app) && lattice_app_get_active_account(self->app) == NULL)
		text = "Sign in to see your chats";
	else if (self->rooms != NULL && lattice_room_list_model_get_space(self->rooms) != NULL)
	{
		title = "Nothing in this space yet";
		text = "Drag chats here from \xe2\x80\x9c" "All rooms\xe2\x80\x9d, or right-click a chat";
	}
	adw_status_page_set_title(ADW_STATUS_PAGE(self->room_empty), title);
	adw_status_page_set_description(ADW_STATUS_PAGE(self->room_empty), text);
}

static void
on_rooms_changed(
	GListModel *model,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	LatticeGtkBackend *self;
	guint i;

	(void)position;
	(void)removed;
	(void)added;
	self = user_data;
	rooms_hold_top(self);
	lattice_gtk_sidebar_update_empty(self);
	gtk_stack_set_visible_child_name(GTK_STACK(self->room_stack),
	                                 g_list_model_get_n_items(model) > 0 ? "rooms" : "empty");
	/* a room joined or created on request opens once it is listed */
	if (self->pending_room != NULL && lattice_gtk_sidebar_select_room(self, self->pending_room))
		g_clear_pointer(&self->pending_room, g_free);
	/* rooms left or forgotten: their panes close (lattice-gtk-tiles.c) */
	lattice_gtk_tiles_drop_gone(self, self->rooms);
	if (self->chat->room_id == NULL)
		return;
	lattice_gtk_invite_bar_update(self->chat);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(room), self->chat->room_id) == 0)
		{
			if (gtk_single_selection_get_selected(self->room_selection) != i)
			{
				g_signal_handlers_block_by_func(self->room_selection, on_selected, self);
				gtk_single_selection_set_selected(self->room_selection, i);
				g_signal_handlers_unblock_by_func(self->room_selection, on_selected, self);
			}
			return;
		}
	}
}

/*
 * lattice_gtk_sidebar_move:
 *
 * Alt+Up / Alt+Down: the previous or next room.
 */
/* ── keeping the list at its top ─────────────────────────────────────── */

/*
 * A GtkListView keeps the first row it shows in place when rows are
 * inserted above it.  On a signed-in start the list is empty and nothing
 * is selected; then the first sync lists rooms in batches, newer ones
 * above older ones, and rooms move up as messages arrive, so the view
 * followed whichever room it showed first and ended anywhere, often at
 * the bottom.  So: while the list shows its top, it stays there, until
 * the user scrolls it.  What the user does (wheel or touchpad, the
 * scrollbar, keys in the list, picking a room further down) decides
 * whether it is at its top.  Rooms that arrive while it is make the view
 * hold its first row (rooms_hold_top()); it leaves the group's heading
 * above that out, which is put right after the frame, as is any other
 * change of position that is not the user's.  make gui-smoke checks it
 * (LATTICE_GUI_SMOKE_ROOMS=start, with LATTICE_GUI_SMOKE_PICK).
 */
#define ROOMS_USER_WINDOW_US (G_USEC_PER_SEC * 3 / 2)

static void
rooms_user_input(
	LatticeGtkBackend *self
){
	self->rooms_user_time = g_get_monotonic_time();
}

static gboolean
rooms_back_to_top(
	gpointer user_data
){
	LatticeGtkBackend *self = user_data;
	GtkAdjustment *adj;

	self->rooms_top_id = 0;
	/* more rooms came between that frame and now, and no frame since has laid
	 * them out: a position set now would hold on to the row that was first
	 * before them.  on_rooms_tick() asks again. */
	if (self->rooms_arrived > 1)
		return G_SOURCE_REMOVE;
	adj = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(self->room_view));
	if (self->rooms_at_top && adj != NULL && gtk_adjustment_get_value(adj) > 0.0)
		gtk_adjustment_set_value(adj, 0.0);
	return G_SOURCE_REMOVE;
}

static void
on_rooms_scrolled(
	GtkAdjustment *adj,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	/* rooms that arrived moved it, whatever the user did just before */
	if (!self->rooms_arrived && g_get_monotonic_time() - self->rooms_user_time < ROOMS_USER_WINDOW_US)
		self->rooms_at_top = gtk_adjustment_get_value(adj) < 1.0;
	else if (self->rooms_at_top && gtk_adjustment_get_value(adj) > 0.0)
	{
		self->rooms_strayed = MAX(self->rooms_strayed, gtk_adjustment_get_value(adj));
		if (self->rooms_top_id == 0)
			/* after the frame: before rows that have just arrived are
			 * laid out, GTK would look for the first one in the wrong place */
			self->rooms_top_id = g_idle_add(rooms_back_to_top, self);
	}
}

/* A frame is over: what was asked of the list has been laid out in it. */
static gboolean
on_rooms_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;

	(void)widget;
	(void)clock;
	if (self->rooms_arrived > 0 && --self->rooms_arrived == 0 && self->rooms_at_top && self->rooms_top_id == 0)
		self->rooms_top_id = g_idle_add(rooms_back_to_top, self);
	if (self->rooms_picked > 0)
		self->rooms_picked--;
	return self->rooms_arrived > 0 || self->rooms_picked > 0 ? G_SOURCE_CONTINUE : G_SOURCE_REMOVE;
}

/* Counts @ticks down in @counter (one of rooms_arrived, rooms_picked): two
 * are over once the layout of this frame, or of the next one, is done. */
static void
rooms_wait_for_layout(
	LatticeGtkBackend *self,
	guint             *counter
){
	if (self->rooms_arrived == 0 && self->rooms_picked == 0)
		gtk_widget_add_tick_callback(GTK_WIDGET(self->room_view), on_rooms_tick, self, NULL);
	*counter = 2;
}

/*
 * rooms_pick:
 *
 * The user (or lattice for them) goes to row @position: the list scrolls to
 * it, unless it is on screen already.  At its top it stays there for a row
 * of the first page, so that rooms still arriving do not carry it off; the
 * rows are about the same height, headers and all.
 */
static void
rooms_pick(
	LatticeGtkBackend *self,
	guint              position
){
	GtkAdjustment *adj = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(self->room_view));
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->room_selection));
	gdouble page = adj != NULL ? gtk_adjustment_get_page_size(adj) : 0.0;
	gdouble upper = adj != NULL ? gtk_adjustment_get_upper(adj) : 0.0;

	if (self->rooms_at_top && (position == 0 || (n > 0 && upper / n * (position + 1) <= page)))
	{
		gtk_list_view_scroll_to(self->room_view, 0, GTK_LIST_SCROLL_NONE, NULL);
		return;
	}
	self->rooms_at_top = FALSE;
	rooms_user_input(self);
	rooms_wait_for_layout(self, &self->rooms_picked);
	gtk_list_view_scroll_to(self->room_view, position, GTK_LIST_SCROLL_NONE, NULL);
}

/*
 * rooms_hold_top:
 *
 * The rooms changed while the list shows its top.  The view holds on to the
 * row it had there; it is told to hold the first one before it lays the new
 * rows out, so nothing has to be put back afterwards.  What still moves
 * until that is done is not the user's.
 */
static void
rooms_hold_top(
	LatticeGtkBackend *self
){
	GtkAdjustment *adj = self->room_view != NULL ? gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(self->room_view)) : NULL;

	/* on its way to a room that was picked */
	if (adj == NULL || self->rooms_picked > 0 || g_list_model_get_n_items(G_LIST_MODEL(self->room_selection)) == 0)
		return;
	if (gtk_adjustment_get_value(adj) < 1.0)
		self->rooms_at_top = TRUE;
	if (!self->rooms_at_top)
		return;
	gtk_list_view_scroll_to(self->room_view, 0, GTK_LIST_SCROLL_NONE, NULL);
	rooms_wait_for_layout(self, &self->rooms_arrived);
}

/* a wheel glide moved the list: the reader's */
static void
on_rooms_wheel_glide(
	gpointer user_data
){
	rooms_user_input(user_data);
}

static gboolean
on_rooms_wheel(
	GtkEventControllerScroll *controller,
	gdouble                   dx,
	gdouble                   dy,
	gpointer                  user_data
){
	(void)controller;
	(void)dx;
	(void)dy;
	rooms_user_input(user_data);
	return FALSE;
}

/* a finger moves the list, or it glides on after one */
static void
on_rooms_touch(
	gdouble  pulled,
	gpointer user_data
){
	(void)pulled;
	rooms_user_input(user_data);
}

static void
on_rooms_pressed(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)gesture;
	(void)n_press;
	(void)x;
	(void)y;
	rooms_user_input(user_data);
}

static gboolean
on_rooms_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	(void)controller;
	(void)keyval;
	(void)keycode;
	(void)state;
	rooms_user_input(user_data);
	return FALSE;
}

/*
 * lattice_gtk_sidebar_user_scrolled:
 *
 * A scroll of the list the user asked for (the gui-smoke's stand-in for
 * the wheel): the list is then where it was put.
 */
void
lattice_gtk_sidebar_user_scrolled(
	LatticeGtkBackend *self
){
	rooms_user_input(self);
}

/* The user's input on the list and its scrollbar, and the position. */
static void
rooms_follow_user(
	LatticeGtkBackend *self,
	GtkWidget         *scroller
){
	GtkEventController *wheel;
	GtkEventController *keys;
	GtkGesture *press;
	GtkGesture *bar_press;
	GtkGesture *bar_drag;

	self->rooms_at_top = TRUE;
	wheel = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_KINETIC);
	gtk_event_controller_set_propagation_phase(wheel, GTK_PHASE_CAPTURE);
	g_signal_connect(wheel, "scroll", G_CALLBACK(on_rooms_wheel), self);
	g_signal_connect_swapped(wheel, "decelerate", G_CALLBACK(rooms_user_input), self);
	gtk_widget_add_controller(scroller, wheel);
	/* the wheel: further, gliding (touchpads stay GTK's) */
	lattice_gtk_wheel_attach(self, scroller, on_rooms_wheel_glide, self);
	lattice_gtk_touch_follow_scroll(scroller, on_rooms_touch, self);
	keys = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_rooms_key), self);
	gtk_widget_add_controller(scroller, keys);
	press = gtk_gesture_click_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(press), GTK_PHASE_CAPTURE);
	g_signal_connect(press, "pressed", G_CALLBACK(on_rooms_pressed), self);
	gtk_widget_add_controller(scroller, GTK_EVENT_CONTROLLER(press));
	/* the scrollbar: pressed, and dragged (each move counts) */
	bar_press = gtk_gesture_click_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(bar_press), GTK_PHASE_CAPTURE);
	g_signal_connect(bar_press, "pressed", G_CALLBACK(on_rooms_pressed), self);
	gtk_widget_add_controller(gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(scroller)),
	                          GTK_EVENT_CONTROLLER(bar_press));
	bar_drag = gtk_gesture_drag_new();
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(bar_drag), GTK_PHASE_CAPTURE);
	g_signal_connect_swapped(bar_drag, "drag-update", G_CALLBACK(rooms_user_input), self);
	gtk_widget_add_controller(gtk_scrolled_window_get_vscrollbar(GTK_SCROLLED_WINDOW(scroller)),
	                          GTK_EVENT_CONTROLLER(bar_drag));
	g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), "value-changed",
	                 G_CALLBACK(on_rooms_scrolled), self);
}

void
lattice_gtk_sidebar_move(
	LatticeGtkBackend *self,
	gint               delta
){
	guint n;
	guint current;
	gint next;

	n = g_list_model_get_n_items(G_LIST_MODEL(self->room_selection));
	if (n == 0)
		return;
	current = gtk_single_selection_get_selected(self->room_selection);
	if (current == GTK_INVALID_LIST_POSITION)
		next = 0;
	else
		next = CLAMP((gint)current + delta, 0, (gint)n - 1);
	gtk_single_selection_set_selected(self->room_selection, (guint)next);
	rooms_pick(self, (guint)next);
}

/*
 * lattice_gtk_sidebar_select_room:
 *
 * Selects (and so opens) @room_id.  A room the list does not show now (the
 * filter, the selected space) opens too, with nothing selected.
 *
 * Returns: whether the room was found
 */
gboolean
lattice_gtk_sidebar_select_room(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	GListModel *model;
	guint i;

	if (room_id == NULL || self->room_selection == NULL)
		return FALSE;
	/* a room in a collapsed group: the group opens first */
	if (self->rooms != NULL && lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
	{
		const gchar *group = lattice_room_list_model_get_group_id(self->rooms, room_id);

		if (lattice_room_list_model_get_group_folded(self->rooms, group))
			lattice_app_set_room_group_collapsed(self->app, group, FALSE, NULL);
	}
	model = G_LIST_MODEL(self->room_selection);
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(room), room_id) == 0)
		{
			gtk_single_selection_set_selected(self->room_selection, i);
			rooms_pick(self, i);
			return TRUE;
		}
	}
	if (self->rooms != NULL && self->chat != NULL && lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
	{
		lattice_gtk_chat_open_room(self->chat, room_id);
		lattice_gtk_sidebar_follow_open_room(self);
		return TRUE;
	}
	return FALSE;
}

/*
 * lattice_gtk_sidebar_update_status:
 *
 * The sidebar title's subtitle: the active account's connection state
 * (its error after it when there is one), or nothing when signed out.
 * While the first sync loads, the library's status line ("Syncing 120 of
 * 400 rooms") replaces the state and the progress bar under the header
 * shows how far it is.
 */
void
lattice_gtk_sidebar_update_status(
	LatticeGtkBackend *self
){
	g_autofree gchar *account = NULL;
	g_autofree gchar *line = NULL;
	LatticeAccount *active;
	const gchar *state;

	/* the state still changes while lattice quits, its title being gone */
	if (self->sidebar_title == NULL || self->closing)
		return;
	account = lattice_app_get_account_label(self->app);
	active = lattice_app_get_active_account(self->app);
	state = lattice_app_get_sync_status(self->app);
	if (state == NULL)
		state = lattice_sync_state_get_label(lattice_app_get_sync_state(self->app));
	if (self->sync_bar != NULL)
	{
		gdouble fraction = lattice_app_get_sync_fraction(self->app);

		gtk_widget_set_visible(self->sync_bar, fraction >= 0.0);
		if (fraction >= 0.0)
			gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(self->sync_bar), fraction);
	}
	if (account == NULL)
		line = g_strdup("");
	else if (active != NULL && lattice_account_get_error(active) != NULL)
		line = g_strdup_printf("%s \xc2\xb7 %s", state, lattice_account_get_error(active));
	else
		line = g_strdup(state);
	adw_window_title_set_subtitle(ADW_WINDOW_TITLE(self->sidebar_title), line);
	gtk_widget_set_tooltip_text(self->sidebar_title, account != NULL ? account : "Not signed in");
}

void
lattice_gtk_sidebar_select_first(
	LatticeGtkBackend *self
){
	GListModel *list = G_LIST_MODEL(self->room_selection);
	guint n = g_list_model_get_n_items(list);
	guint i;

	/* the first room: smart folders come first in the list, but are none */
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(list, i);

		if (lattice_room_list_item_get_smart_folder_id(room) == NULL)
		{
			gtk_single_selection_set_selected(self->room_selection, i);
			return;
		}
	}
}

/* Ctrl+K: the room search. */
void
lattice_gtk_sidebar_focus_search(
	LatticeGtkBackend *self
){
	adw_overlay_split_view_set_show_sidebar(self->split, TRUE);
	gtk_widget_grab_focus(self->room_search);
}

static void
on_search_changed(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	LatticeGtkBackend *self;

	self = user_data;
	lattice_room_list_model_set_filter_text(self->rooms, gtk_editable_get_text(GTK_EDITABLE(entry)));
	lattice_gtk_sidebar_update_empty(self);
}

/* Enter in the search opens the first match. */
static void
on_search_activate(
	GtkSearchEntry *entry,
	gpointer        user_data
){
	LatticeGtkBackend *self;

	self = user_data;
	/* ::search-changed comes a moment after the typing: a quick Enter would
	 * open the first match of what was typed before */
	on_search_changed(entry, self);
	lattice_gtk_sidebar_select_first(self);
	if (self->chat->room_id != NULL)
		lattice_gtk_composer_focus(self->chat);
}

/*
 * lattice_gtk_sidebar_bind:
 *
 * (Re)binds the list to lattice_app_get_rooms(): at start-up, and when
 * the app's room list changes (the demo account activating).
 */
void
lattice_gtk_sidebar_bind(
	LatticeGtkBackend *self
){
	LatticeRoomListModel *rooms;
	gboolean another;

	rooms = lattice_app_get_rooms(self->app);
	/* another account's list (or none): what is open writes as the account
	 * before, whether this one is in the room or not */
	another = self->rooms != NULL && self->rooms != rooms;
	if (self->rooms != NULL && self->rooms_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->rooms_changed_id);
	if (self->rooms != NULL && self->groups_changed_id != 0)
		g_signal_handler_disconnect(self->rooms, self->groups_changed_id);
	self->groups_changed_id = 0;
	g_clear_object(&self->rooms);
	self->rooms = g_object_ref(rooms);
	/* the same rooms as a GtkSectionModel: a header over each group */
	g_clear_object(&self->room_sections);
	self->room_sections = lattice_gtk_room_sections_new(rooms);
	gtk_single_selection_set_model(self->room_selection, self->room_sections);
	gtk_single_selection_set_selected(self->room_selection, GTK_INVALID_LIST_POSITION);
	self->rooms_changed_id = g_signal_connect_after(rooms, "items-changed", G_CALLBACK(on_rooms_changed), self);
	/* collapsed, expanded, reordered: the group rows and the footer */
	self->groups_changed_id = g_signal_connect_swapped(rooms, "groups-changed",
	                                                   G_CALLBACK(lattice_gtk_room_groups_refresh), self);
	lattice_gtk_room_groups_refresh(self);
	lattice_gtk_sidebar_update_empty(self);
	gtk_stack_set_visible_child_name(GTK_STACK(self->room_stack),
	                                 lattice_room_list_model_get_n_rooms(rooms) > 0 ? "rooms" : "empty");
	lattice_gtk_sidebar_update_status(self);
	lattice_gtk_spaces_bind(self);

	if (another)
		lattice_gtk_tiles_close_all(self);
	else
		lattice_gtk_tiles_drop_gone(self, rooms);
	if (self->chat != NULL && self->chat->room_id != NULL)
		on_rooms_changed(G_LIST_MODEL(rooms), 0, 0, 0, self);
}

/*
 * lattice_gtk_sidebar_new:
 *
 * The sidebar: a header with the app menu, the search entry and the room
 * list (or, signed out, a status page).
 */
GtkWidget *
lattice_gtk_sidebar_new(
	LatticeGtkBackend *self
){
	GtkWidget *toolbar;
	GtkWidget *header;
	GtkWidget *menu_button;
	GtkWidget *box;
	GtkWidget *empty;
	GtkWidget *scroller;
	g_autoptr(GMenu) menu = NULL;
	g_autoptr(GtkListItemFactory) factory = NULL;

	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	self->sidebar_title = adw_window_title_new("lattice", NULL);
	adw_header_bar_set_title_widget(ADW_HEADER_BAR(header), self->sidebar_title);
	menu = g_menu_new();
	{
		/* side-by-side rooms (lattice-gtk-tiles.c) */
		g_autoptr(GMenu) layout = g_menu_new();

		g_menu_append(layout, "Columns", "app.tile-layout::columns");
		g_menu_append(layout, "Rows", "app.tile-layout::rows");
		g_menu_append(layout, "Grid", "app.tile-layout::grid");
		g_menu_append(layout, "Main and stack", "app.tile-layout::main");
		g_menu_append(layout, "Close pane", "app.pane-close");
		g_menu_append_submenu(menu, "Layout", G_MENU_MODEL(layout));
	}
	g_menu_append(menu, "Preferences", "app.preferences");
	g_menu_append(menu, "Security & Privacy", "app.security");
	/* a phone has none to look up; with one plugged in Ctrl+? shows them */
	if (!lattice_gtk_is_touch())
		g_menu_append(menu, "Keyboard Shortcuts", "app.shortcuts");
	g_menu_append(menu, "About lattice", "app.about");
	menu_button = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu_button), "open-menu-symbolic");
	gtk_menu_button_set_menu_model(GTK_MENU_BUTTON(menu_button), G_MENU_MODEL(menu));
	gtk_widget_set_tooltip_text(menu_button, "Main menu");
	adw_header_bar_pack_end(ADW_HEADER_BAR(header), menu_button);
	adw_header_bar_pack_start(ADW_HEADER_BAR(header), lattice_gtk_account_button_new(self));
	{
		/* Home: the dashboard (lattice-gtk-dashboard.c) */
		GtkWidget *home = gtk_button_new_from_icon_name("go-home-symbolic");

		gtk_widget_set_tooltip_text(home, "Home");
		g_signal_connect_swapped(home, "clicked", G_CALLBACK(lattice_gtk_show_home), self);
		adw_header_bar_pack_start(ADW_HEADER_BAR(header), home);
	}
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	/* the first sync's progress: a thin bar under the header, hidden
	 * unless a first sync loads (lattice_gtk_sidebar_update_status()) */
	self->sync_bar = gtk_progress_bar_new();
	gtk_widget_add_css_class(self->sync_bar, "osd");
	gtk_widget_set_visible(self->sync_bar, FALSE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->sync_bar), GTK_ACCESSIBLE_PROPERTY_LABEL, "Sync progress", -1);
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), self->sync_bar);

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	self->room_search = gtk_search_entry_new();
	gtk_search_entry_set_placeholder_text(GTK_SEARCH_ENTRY(self->room_search),
	                                      lattice_gtk_is_touch() ? "Search rooms" : "Search rooms (Ctrl+K)");
	gtk_widget_set_margin_start(self->room_search, 10);
	gtk_widget_set_margin_end(self->room_search, 10);
	gtk_widget_set_margin_top(self->room_search, 2);
	g_signal_connect(self->room_search, "search-changed", G_CALLBACK(on_search_changed), self);
	g_signal_connect(self->room_search, "activate", G_CALLBACK(on_search_activate), self);
	gtk_box_append(GTK_BOX(box), self->room_search);

	self->room_stack = gtk_stack_new();
	gtk_widget_set_vexpand(self->room_stack, TRUE);
	empty = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(empty), "system-users-symbolic");
	self->room_empty = empty;
	lattice_gtk_sidebar_update_empty(self);
	gtk_widget_add_css_class(empty, "compact");
	gtk_stack_add_named(GTK_STACK(self->room_stack), empty, "empty");

	factory = gtk_signal_list_item_factory_new();
	g_signal_connect(factory, "setup", G_CALLBACK(on_setup), self);
	g_signal_connect(factory, "bind", G_CALLBACK(on_bind), self);
	g_signal_connect(factory, "unbind", G_CALLBACK(on_unbind), self);
	self->room_selection = gtk_single_selection_new(NULL);
	gtk_single_selection_set_autoselect(self->room_selection, FALSE);
	gtk_single_selection_set_can_unselect(self->room_selection, TRUE);
	g_signal_connect(self->room_selection, "notify::selected", G_CALLBACK(on_selected), self);
	self->room_view = GTK_LIST_VIEW(gtk_list_view_new(g_object_ref(GTK_SELECTION_MODEL(self->room_selection)),
	                                                  g_object_ref(factory)));
	gtk_widget_add_css_class(GTK_WIDGET(self->room_view), "navigation-sidebar");
	{
		/* choosing a room (a click, Enter) puts the cursor in its
		 * composer; arrow keys only move through the list */
		GtkEventController *events = gtk_event_controller_legacy_new();

		/* capture: it sees the release before the rows' own gestures,
		 * which claim the click; it never claims anything itself */
		gtk_event_controller_set_propagation_phase(events, GTK_PHASE_CAPTURE);
		g_signal_connect(events, "event", G_CALLBACK(on_room_list_event), self);
		gtk_widget_add_controller(GTK_WIDGET(self->room_view), events);
		g_signal_connect(self->room_view, "activate", G_CALLBACK(on_room_activated), self);
	}
	{
		/* the groups' headers (lattice-gtk-room-groups.c) */
		g_autoptr(GtkListItemFactory) headers = lattice_gtk_room_groups_header_factory(self);

		gtk_list_view_set_header_factory(self->room_view, headers);
	}
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(self->room_view));
	rooms_follow_user(self, scroller);
	{
		/* the list, then the collapsed groups after its last shown group */
		GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

		gtk_widget_set_vexpand(scroller, TRUE);
		gtk_box_append(GTK_BOX(column), scroller);
		self->group_footer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
		gtk_widget_add_css_class(self->group_footer, "lattice-room-group-rows");
		gtk_widget_set_visible(self->group_footer, FALSE);
		gtk_box_append(GTK_BOX(column), self->group_footer);
		gtk_stack_add_named(GTK_STACK(self->room_stack), column, "rooms");
	}
	gtk_box_append(GTK_BOX(box), self->room_stack);
	gtk_widget_set_hexpand(box, TRUE);
	{
		/* the spaces rail left of the list (hidden without spaces) */
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		gtk_box_append(GTK_BOX(row), lattice_gtk_spaces_rail_new(self));
		gtk_box_append(GTK_BOX(row), box);
		adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), row);
	}
	return toolbar;
}

/*
 * lattice_gtk_sidebar_follow_open_room:
 *
 * The focused pane changed (lattice-gtk-tiles.c): the room list selects
 * its room without opening anything, or nothing for an empty pane.
 */
void
lattice_gtk_sidebar_follow_open_room(
	LatticeGtkBackend *self
){
	GListModel *model;
	guint i;

	if (self->room_selection == NULL)
		return;
	model = G_LIST_MODEL(self->room_selection);
	g_signal_handlers_block_by_func(self->room_selection, on_selected, self);
	gtk_single_selection_set_selected(self->room_selection, GTK_INVALID_LIST_POSITION);
	for (i = 0; self->chat != NULL && self->chat->room_id != NULL && i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeRoomListItem) room = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(room), self->chat->room_id) == 0)
		{
			gtk_single_selection_set_selected(self->room_selection, i);
			break;
		}
	}
	g_signal_handlers_unblock_by_func(self->room_selection, on_selected, self);
}

/*
 * lattice_gtk_show_home:
 *
 * The dashboard: no room selected, the focused pane shows the home page
 * (and holds the dashboard), the room info pane closes.
 */
void
lattice_gtk_show_home(
	LatticeGtkBackend *self
){
	if (self->chat == NULL)
		return;
	gtk_single_selection_set_selected(self->room_selection, GTK_INVALID_LIST_POSITION);
	lattice_gtk_chat_open_room(self->chat, NULL);
	if (self->chat->home_bin != NULL)
		lattice_gtk_dashboard_attach(self, self->chat->home_bin);
	lattice_gtk_chat_update_welcome(self->chat);
	lattice_gtk_threads_room_changed(self, NULL);
	adw_window_title_set_title(self->chat->title, "Home");
	if (adw_overlay_split_view_get_collapsed(self->split))
		adw_overlay_split_view_set_show_sidebar(self->split, FALSE);
}

/* ── make gui-smoke: a room's menu, with spaces ──────────────────────── */

#define SPACES_SMOKE_ROOM   "!lobby:mock.test"
#define SPACES_SMOKE_SPACE  "!space0:mock.test"
#define SPACES_SMOKE_WAIT_US (8 * G_USEC_PER_SEC)
#define SPACES_SMOKE_DRAG_US (25 * G_USEC_PER_SEC)

typedef struct
{
	LatticeGtkBackend *self;
	GSourceFunc        next;      /* the screenshot, which ends the run */
	GtkWidget         *popover;   /* weak: the open menu */
	gint64             until;
	guint              step;
} SpacesSmoke;

/* The row or button whose menu is @id's. */
static GtkWidget *
spaces_smoke_anchor(
	GtkWidget   *widget,
	const gchar *id
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (g_object_get_data(G_OBJECT(widget), "lattice-read-menu") != NULL &&
	    g_strcmp0(g_object_get_data(G_OBJECT(widget), "lattice-room-id"), id) == 0)
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL; child = gtk_widget_get_next_sibling(child))
		found = spaces_smoke_anchor(child, id);
	return found;
}

/* The menu's entries about spaces into @out; the one called @label, or
 * the first of all when that is NULL. */
static GtkWidget *
spaces_smoke_entries(
	GtkWidget   *widget,
	const gchar *label,
	GString     *out
){
	GtkWidget *child;
	GtkWidget *found = NULL;

	if (GTK_IS_BUTTON(widget))
	{
		GtkWidget *text = gtk_button_get_child(GTK_BUTTON(widget));
		const gchar *name = GTK_IS_LABEL(text) ? gtk_label_get_text(GTK_LABEL(text)) : "";

		if (out != NULL && (g_str_has_prefix(name, "Add to ") || g_str_has_prefix(name, "Remove from ")))
			g_string_append_printf(out, " [%s]", name);
		return label == NULL || strcmp(name, label) == 0 ? widget : NULL;
	}
	for (child = gtk_widget_get_first_child(widget); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *one = spaces_smoke_entries(child, label, out);

		if (found == NULL)
			found = one;
	}
	return found;
}

static gboolean
spaces_smoke_open(
	SpacesSmoke *s,
	const gchar *id
){
	GtkWidget *anchor = spaces_smoke_anchor(s->self->window, id);
	GtkWidget *child;

	g_clear_weak_pointer(&s->popover);
	if (anchor == NULL)
	{
		g_print("gui-smoke: spaces: no row for %s\n", id);
		return FALSE;
	}
	read_menu_show(s->self, anchor, 10, 10);
	for (child = gtk_widget_get_first_child(anchor); child != NULL; child = gtk_widget_get_next_sibling(child))
		if (GTK_IS_POPOVER(child))
			g_set_weak_pointer(&s->popover, child);
	return s->popover != NULL;
}

static void
spaces_smoke_close(
	SpacesSmoke *s
){
	if (s->popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(s->popover));
	g_clear_weak_pointer(&s->popover);
}

/* Presses the menu's entry @label. */
static void
spaces_smoke_press(
	SpacesSmoke *s,
	const gchar *label
){
	GtkWidget *entry = s->popover != NULL ? spaces_smoke_entries(s->popover, label, NULL) : NULL;

	if (entry == NULL)
		g_print("gui-smoke: spaces: no entry \"%s\"\n", label);
	else
		g_signal_emit_by_name(entry, "clicked");
	g_clear_weak_pointer(&s->popover);
}

static void
spaces_smoke_print(
	SpacesSmoke *s,
	const gchar *what
){
	g_autoptr(GString) entries = g_string_new(NULL);

	if (s->popover != NULL)
		(void)spaces_smoke_entries(s->popover, "", entries);
	/* with many spaces only how many: the height is what counts there */
	if (entries->len > 200)
		g_string_assign(entries, " many");
	g_print("gui-smoke: spaces: %s:%s\n", what, entries->len > 0 ? entries->str : " nothing");
}

/* Where the first entry lies in the menu, and whether all of the menu is
 * on the screen. */
static void
spaces_smoke_place(
	SpacesSmoke *s
){
	GtkWidget *contents = s->popover != NULL ? gtk_widget_get_first_child(s->popover) : NULL;
	GtkWidget *first = contents != NULL ? spaces_smoke_entries(contents, NULL, NULL) : NULL;
	GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(s->self->window));
	GdkMonitor *monitor = gdk_display_get_monitor_at_surface(gtk_widget_get_display(s->self->window), surface);
	GdkRectangle screen = { 0, 0, 0, 0 };
	graphene_rect_t box;

	if (first == NULL || monitor == NULL || !gtk_widget_compute_bounds(first, contents, &box))
	{
		g_print("gui-smoke: spaces: the menu is not there\n");
		return;
	}
	gdk_monitor_get_geometry(monitor, &screen);
	g_print("gui-smoke: spaces: first entry %.0f px from the menu's edge, menu %s the screen\n",
	        (gdouble)MIN(box.origin.x, box.origin.y),
	        gtk_widget_get_height(contents) <= screen.height ? "fits" : "is higher than");
}

/* How many rooms the space itself has now. */
static guint
spaces_smoke_rooms(
	SpacesSmoke *s
){
	g_autoptr(GListModel) rooms = lattice_room_list_model_list_in_space(s->self->rooms, SPACES_SMOKE_SPACE, TRUE);

	return g_list_model_get_n_items(rooms);
}

static gboolean
spaces_smoke_step(
	gpointer user_data
){
	SpacesSmoke *s = user_data;
	gboolean dragged = g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_SPACES"), "drag") == 0;

	switch (s->step)
	{
	case 0:
		/* the real pointer begins at this line (tests/gi/real-drag.py) */
		if (dragged)
		{
			g_print("gui-smoke: spaces: ready to drag\n");
			s->until = g_get_monotonic_time() + SPACES_SMOKE_DRAG_US;
			s->step = 4;
			return G_SOURCE_CONTINUE;
		}
		/* somebody invited the user to a room */
		{
			g_autoptr(LatticeRoomData) data = lattice_room_data_new("!invited:mock.test", "Invited");

			lattice_room_data_set_flags(data, LATTICE_ROOM_FLAGS_INVITE);
			lattice_room_list_model_update_room(s->self->rooms, data);
		}
		(void)spaces_smoke_open(s, SPACES_SMOKE_ROOM);
		s->step++;
		return G_SOURCE_CONTINUE;
	case 1:
		spaces_smoke_place(s);
		spaces_smoke_print(s, "a room's menu");
		spaces_smoke_press(s, "Add to Space 0");
		s->until = g_get_monotonic_time() + SPACES_SMOKE_WAIT_US;
		s->step++;
		return G_SOURCE_CONTINUE;
	case 2:
		if (spaces_smoke_rooms(s) == 0 && g_get_monotonic_time() < s->until)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: spaces: added: %u in the space\n", spaces_smoke_rooms(s));
		(void)spaces_smoke_open(s, SPACES_SMOKE_ROOM);
		spaces_smoke_print(s, "its menu then");
		spaces_smoke_press(s, "Remove from Space 0");
		s->until = g_get_monotonic_time() + SPACES_SMOKE_WAIT_US;
		s->step++;
		return G_SOURCE_CONTINUE;
	case 3:
		if (spaces_smoke_rooms(s) > 0 && g_get_monotonic_time() < s->until)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: spaces: removed: %u in the space\n", spaces_smoke_rooms(s));
		(void)spaces_smoke_open(s, "!invited:mock.test");
		spaces_smoke_print(s, "an invitation's menu");
		spaces_smoke_close(s);
		break;
	default:
		if (spaces_smoke_rooms(s) == 0 && g_get_monotonic_time() < s->until)
			return G_SOURCE_CONTINUE;
		g_print("gui-smoke: spaces: dragged: %u in the space\n", spaces_smoke_rooms(s));
		break;
	}
	g_timeout_add(300, s->next, s->self);
	g_free(s);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_sidebar_smoke_spaces:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_SPACES=1, signed in to a mock with
 * spaces): a room's menu puts it into a space and takes it out, offers only
 * the spaces the user may change, keeps its entries off its edge and fits
 * the screen; an invitation's offers none.  With "drag" it
 * says when it is ready, and a real pointer drops the room on the space.
 */
void
lattice_gtk_sidebar_smoke_spaces(
	LatticeGtkBackend *self,
	GSourceFunc        next
){
	SpacesSmoke *s = g_new0(SpacesSmoke, 1);

	s->self = self;
	s->next = next;
	g_timeout_add(500, spaces_smoke_step, s);
}
