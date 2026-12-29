/* lattice-gtk-spaces.c - the spaces rail and the space browser
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The rail is a narrow column left of the room list: "All rooms", then
 * one avatar per joined space (liblattice's lattice_room_list_model_
 * list_spaces()), each with the unread total of its rooms (sub-spaces
 * included).  Choosing one sets the room list's space filter; the
 * library decides what belongs to a space.  Right-click (or a long
 * press) offers "Mark all as read" for that space, or for every room on
 * "All rooms" (lattice_app_mark_all_read()).  A room dragged from the list
 * onto a space is added to it; a room's right-click menu adds it to a space
 * or takes it out.  The plus button makes a new space.  The rail is a handful of
 * buttons (a user has few spaces), rebuilt only when the spaces or their
 * counts change.
 *
 * The browser (the compass button) shows the chosen space's hierarchy
 * from lattice_app_get_space_hierarchy_async(): every room and
 * sub-space, joined or not, with Join (through the `via` servers the
 * space lists) or Open, and, for those allowed to change the space,
 * Remove and "Add a room".  Every label is plain text: names and topics
 * come from strangers.
 *
 * Screenshots: LATTICE_SCREENSHOT_SPACE=<room id> selects a space when
 * the list is bound; LATTICE_SCREENSHOT_SPACE_BROWSE=1 opens its
 * browser.
 */

#include "lattice-gtk-private.h"

#define RAIL_KEY "lattice-space-rail"

typedef struct
{
	LatticeGtkBackend *self;
	GtkWidget         *column;     /* the whole rail */
	GtkWidget         *rail;       /* the box of buttons */
	GtkWidget         *browse;     /* the compass button */
	GtkWidget         *all;        /* "All rooms" */
	LatticeRoomListModel *rooms;   /* ref: the bound list */
	gchar             *signature;  /* spaces + counts last drawn */
	gboolean           filling;
	gchar             *pending;    /* a new space to choose once it is there */
} Rail;

static void
rail_free(
	gpointer data
){
	Rail *r;

	r = data;
	if (r->rooms != NULL)
		g_signal_handlers_disconnect_by_data(r->rooms, r);
	g_clear_object(&r->rooms);
	g_free(r->signature);
	g_free(r->pending);
	g_free(r);
}

static Rail *
rail_of(
	LatticeGtkBackend *self
){
	return g_object_get_data(G_OBJECT(self), RAIL_KEY);
}

/* A button's avatar with an unread badge in its corner. */
static GtkWidget *
rail_button(
	Rail        *r,
	const gchar *label,
	const gchar *icon,
	const gchar *avatar_mxc,
	guint        unread,
	gboolean     highlight
){
	GtkWidget *button;
	GtkWidget *overlay;
	GtkWidget *avatar;

	button = gtk_toggle_button_new();
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "lattice-space-button");
	gtk_widget_set_tooltip_text(button, label);
	overlay = gtk_overlay_new();
	avatar = adw_avatar_new(lattice_gtk_zoom_px(r->self, 32), label, icon == NULL);
	gtk_widget_set_margin_top(avatar, 5);
	gtk_widget_set_margin_end(avatar, 5);
	gtk_widget_set_margin_start(avatar, 1);
	gtk_widget_set_margin_bottom(avatar, 1);
	if (icon != NULL)
		adw_avatar_set_icon_name(ADW_AVATAR(avatar), icon);
	else if (avatar_mxc != NULL)
		lattice_gtk_media_load_avatar(r->self, avatar, avatar_mxc);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), avatar);
	if (unread > 0)
	{
		g_autofree gchar *count = (unread > 99) ? g_strdup("99+") : g_strdup_printf("%u", unread);
		GtkWidget *badge = gtk_label_new(count);

		gtk_widget_add_css_class(badge, "lattice-space-badge");
		if (highlight)
			gtk_widget_add_css_class(badge, "highlight");
		gtk_widget_set_halign(badge, GTK_ALIGN_END);
		gtk_widget_set_valign(badge, GTK_ALIGN_START);
		gtk_widget_set_can_target(badge, FALSE);
		gtk_overlay_add_overlay(GTK_OVERLAY(overlay), badge);
	}
	gtk_button_set_child(GTK_BUTTON(button), overlay);
	/* right-click: "Mark all as read" of this space ("lattice-space-id",
	 * set by the caller; none on "All rooms": every room) */
	lattice_gtk_add_read_menu(r->self, button, TRUE);
	return button;
}

/* Whether any room of @space_id (nested included) has a mention. */
static gboolean
space_highlight(
	LatticeRoomListModel *rooms,
	const gchar          *space_id
){
	g_autoptr(GListModel) items = lattice_room_list_model_list_in_space(rooms, space_id, FALSE);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(items, i);

		if (lattice_room_list_item_get_highlight_count(item) > 0)
			return TRUE;
	}
	return FALSE;
}

/* ── putting rooms into spaces ───────────────────────────────────────── */

static void
on_child_added(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Added to the space");
}

static void
on_child_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_gtk_toast(user_data, error->message);
	else
		lattice_gtk_toast(user_data, "Removed from the space");
}

/* Whether the space itself lists @room_id (not one of its sub-spaces). */
static gboolean
space_lists(
	LatticeGtkBackend *self,
	const gchar       *space_id,
	const gchar       *room_id
){
	g_autoptr(GListModel) items = lattice_room_list_model_list_in_space(self->rooms, space_id, TRUE);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(items); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(items, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), room_id) == 0)
			return TRUE;
	}
	return FALSE;
}

/* Adds @room_id to the space or takes it out; the library checks whether
 * the user may, and the answer is a toast. */
static gboolean
space_change(
	LatticeGtkBackend *self,
	const gchar       *space_id,
	const gchar       *room_id,
	gboolean           add
){
	LatticeRoom *space;

	if (lattice_app_get_active_account(self->app) == NULL)
	{
		lattice_gtk_toast(self, "The offline demo cannot change spaces");
		return FALSE;
	}
	space = lattice_app_get_room(self->app, space_id);
	if (space == NULL || room_id == NULL)
		return FALSE;
	if (add)
		lattice_room_add_space_child_async(space, room_id, NULL, FALSE, NULL, on_child_added, self);
	else
		lattice_room_remove_space_child_async(space, room_id, NULL, on_child_removed, self);
	return TRUE;
}

/* A room from the list, dropped on a space's button. */
static gboolean
on_space_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *button = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target));
	const gchar *space_id = g_object_get_data(G_OBJECT(button), "lattice-space-id");
	LatticeRoomListItem *item = g_value_get_object(value);

	(void)x;
	(void)y;
	if (item == NULL || space_id == NULL || self->rooms == NULL)
		return FALSE;
	if (space_lists(self, space_id, lattice_room_list_item_get_room_id(item)))
	{
		lattice_gtk_toast(self, "Already in this space");
		return FALSE;
	}
	return space_change(self, space_id, lattice_room_list_item_get_room_id(item), TRUE);
}

static void
on_space_item_clicked(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	space_change(user_data, g_object_get_data(G_OBJECT(button), "lattice-space-id"),
	             g_object_get_data(G_OBJECT(button), "lattice-room-id"),
	             g_object_get_data(G_OBJECT(button), "lattice-add") != NULL);
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
}

/**
 * lattice_gtk_spaces_fill_room_menu:
 * @self: the backend
 * @box: a room's menu
 * @room_id: the room
 *
 * Appends "Spaces": "Add to" or "Remove from" for each joined space whose
 * rooms the user may change.  Nothing without such a space, and nothing for
 * an invitation: a room goes into a space once it was joined.
 */
void
lattice_gtk_spaces_fill_room_menu(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *room_id
){
	g_autoptr(GListModel) spaces = NULL;
	LatticeRoomListItem *room;
	gboolean titled = FALSE;
	guint i;

	if (self->rooms == NULL || room_id == NULL || lattice_app_get_active_account(self->app) == NULL)
		return;
	room = lattice_room_list_model_lookup(self->rooms, room_id);
	if (room == NULL || (lattice_room_list_item_get_flags(room) & LATTICE_ROOM_FLAGS_INVITE))
		return;
	spaces = lattice_room_list_model_list_spaces(self->rooms);
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(spaces, i);
		const gchar *space_id = lattice_room_list_item_get_room_id(item);
		LatticeRoom *space = lattice_app_get_room(self->app, space_id);
		gboolean listed = space_lists(self, space_id, room_id);
		g_autofree gchar *label = NULL;
		GtkWidget *button;
		GtkWidget *text;

		/* a space whose settings are still on their way is offered: the
		 * library refuses what the user may not do */
		if (space == NULL ||
		    (lattice_room_get_ready(space) && !lattice_room_can(space, LATTICE_ROOM_PERMISSION_MANAGE_SPACE)))
			continue;
		if (!titled)
		{
			GtkWidget *title = gtk_label_new("Spaces");

			gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
			gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
			gtk_widget_add_css_class(title, "dim-label");
			gtk_widget_add_css_class(title, "caption-heading");
			gtk_widget_set_margin_start(title, 12);
			gtk_widget_set_margin_top(title, 6);
			gtk_widget_set_margin_bottom(title, 3);
			gtk_box_append(GTK_BOX(box), title);
			titled = TRUE;
		}
		label = g_strdup_printf(listed ? "Remove from %s" : "Add to %s", lattice_room_list_item_get_name(item));
		button = gtk_button_new();
		text = gtk_label_new(label);
		gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
		/* a stranger may have named the space */
		gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
		gtk_label_set_max_width_chars(GTK_LABEL(text), 32);
		gtk_button_set_child(GTK_BUTTON(button), text);
		gtk_widget_add_css_class(button, "flat");
		g_object_set_data_full(G_OBJECT(button), "lattice-space-id", g_strdup(space_id), g_free);
		g_object_set_data_full(G_OBJECT(button), "lattice-room-id", g_strdup(room_id), g_free);
		g_object_set_data(G_OBJECT(button), "lattice-add", listed ? NULL : button);
		g_signal_connect(button, "clicked", G_CALLBACK(on_space_item_clicked), self);
		gtk_box_append(GTK_BOX(box), button);
	}
}

static void
on_space_toggled(
	GtkToggleButton *button,
	gpointer         user_data
){
	Rail *r;
	const gchar *space_id;

	r = user_data;
	if (r->filling || !gtk_toggle_button_get_active(button) || r->rooms == NULL)
		return;
	space_id = g_object_get_data(G_OBJECT(button), "lattice-space-id");
	lattice_room_list_model_set_space(r->rooms, space_id);
	/* from one empty list to another nothing changes in the list */
	lattice_gtk_sidebar_update_empty(r->self);
	gtk_widget_set_sensitive(r->browse, space_id != NULL);
}

static gboolean rail_select(Rail *r, const gchar *space_id);

/*
 * rail_fill:
 *
 * Rebuilds the buttons when the joined spaces or their counts changed.
 * A space that went away (left) resets the filter to all rooms.
 */
static void
rail_fill(
	Rail *r
){
	g_autoptr(GListModel) spaces = NULL;
	g_autoptr(GString) signature = NULL;
	GtkWidget *child;
	GtkWidget *first;
	const gchar *current;
	gboolean current_found;
	guint i;

	if (r->rooms == NULL)
		return;
	spaces = lattice_room_list_model_list_spaces(r->rooms);
	current = lattice_room_list_model_get_space(r->rooms);
	/* not the current space: choosing one must not rebuild the button being toggled */
	signature = g_string_new(NULL);
	g_string_append_printf(signature, "%u", lattice_room_list_model_get_total_unread(r->rooms));
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) space = g_list_model_get_item(spaces, i);
		const gchar *id = lattice_room_list_item_get_room_id(space);

		g_string_append_printf(signature, "|%s\n%s\n%s\n%u%c", id, lattice_room_list_item_get_name(space),
		                       lattice_room_list_item_get_avatar_mxc(space) != NULL
		                       ? lattice_room_list_item_get_avatar_mxc(space) : "",
		                       lattice_room_list_model_get_space_unread(r->rooms, id),
		                       space_highlight(r->rooms, id) ? 'h' : '-');
	}
	if (g_strcmp0(signature->str, r->signature) == 0)
		return;
	g_free(r->signature);
	r->signature = g_strdup(signature->str);

	r->filling = TRUE;
	while ((child = gtk_widget_get_first_child(r->rail)) != NULL)
		gtk_box_remove(GTK_BOX(r->rail), child);
	r->all = rail_button(r, "All rooms", "view-grid-symbolic", NULL,
	                     lattice_room_list_model_get_total_unread(r->rooms), FALSE);
	g_signal_connect(r->all, "toggled", G_CALLBACK(on_space_toggled), r);
	gtk_box_append(GTK_BOX(r->rail), r->all);
	first = r->all;
	current_found = FALSE;
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) space = g_list_model_get_item(spaces, i);
		const gchar *id = lattice_room_list_item_get_room_id(space);
		g_autofree gchar *tooltip = NULL;
		guint unread = lattice_room_list_model_get_space_unread(r->rooms, id);
		GtkWidget *button;

		button = rail_button(r, lattice_room_list_item_get_name(space), NULL,
		                     lattice_room_list_item_get_avatar_mxc(space), unread, space_highlight(r->rooms, id));
		tooltip = (unread > 0) ? g_strdup_printf("%s (%u unread)", lattice_room_list_item_get_name(space), unread)
		                       : g_strdup(lattice_room_list_item_get_name(space));
		gtk_widget_set_tooltip_text(button, tooltip);
		g_object_set_data_full(G_OBJECT(button), "lattice-space-id", g_strdup(id), g_free);
		gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), GTK_TOGGLE_BUTTON(first));
		g_signal_connect(button, "toggled", G_CALLBACK(on_space_toggled), r);
		{
			GtkDropTarget *target = gtk_drop_target_new(LATTICE_TYPE_ROOM_LIST_ITEM, GDK_ACTION_MOVE);

			g_signal_connect(target, "drop", G_CALLBACK(on_space_drop), r->self);
			gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(target));
		}
		gtk_box_append(GTK_BOX(r->rail), button);
		if (g_strcmp0(id, current) == 0)
		{
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(button), TRUE);
			current_found = TRUE;
		}
	}
	if (!current_found)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(r->all), TRUE);
	r->filling = FALSE;
	if (!current_found && current != NULL)
		lattice_room_list_model_set_space(r->rooms, NULL);
	gtk_widget_set_sensitive(r->browse, current_found);
	/* hide the rail entirely for accounts without spaces */
	gtk_widget_set_visible(r->column, g_list_model_get_n_items(spaces) > 0);
	/* a new space was waited for */
	if (r->pending != NULL && rail_select(r, r->pending))
		g_clear_pointer(&r->pending, g_free);
}

static void
on_rooms_items_changed(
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
	rail_fill(user_data);
}

/* Selects @space_id in the rail (and the filter); FALSE if it is not there. */
static gboolean
rail_select(
	Rail        *r,
	const gchar *space_id
){
	GtkWidget *child;

	for (child = gtk_widget_get_first_child(r->rail); child != NULL; child = gtk_widget_get_next_sibling(child))
	{
		if (g_strcmp0(g_object_get_data(G_OBJECT(child), "lattice-space-id"), space_id) == 0)
		{
			gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(child), TRUE);
			return TRUE;
		}
	}
	return FALSE;
}

/**
 * lattice_gtk_spaces_show_new:
 * @self: the backend
 * @space_id: a space just made
 * @filled: whether rooms were put into it
 *
 * Shows the new space in the rail.  One with rooms is chosen; for an empty
 * one the list goes to all rooms, to drag some onto it.
 */
void
lattice_gtk_spaces_show_new(
	LatticeGtkBackend *self,
	const gchar       *space_id,
	gboolean           filled
){
	Rail *r = rail_of(self);

	if (r == NULL || r->rooms == NULL)
		return;
	g_clear_pointer(&r->pending, g_free);
	if (filled)
	{
		if (!rail_select(r, space_id))
			r->pending = g_strdup(space_id);
		return;
	}
	if (r->all != NULL)
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(r->all), TRUE);
	lattice_gtk_toast(self, "Space created: drag chats onto it, or right-click a chat");
}

static void
on_mute_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	const gchar *space_id = g_object_get_data(G_OBJECT(button), "lattice-space-id");
	const gchar *room_id = g_object_get_data(G_OBJECT(button), "lattice-room-id");
	const gchar *said;
	gboolean muted;
	gboolean set;
	g_autoptr(GError) error = NULL;

	if (space_id != NULL)
	{
		muted = !lattice_app_get_space_muted(self->app, space_id);
		set = lattice_app_set_space_muted(self->app, space_id, muted, &error);
		said = muted ? "Muted on this device: rooms in this space no longer notify"
		             : "Rooms in this space notify again";
	}
	else
	{
		muted = !lattice_app_get_room_muted(self->app, room_id);
		set = lattice_app_set_room_muted(self->app, room_id, muted, &error);
		said = muted ? "Muted on this device: this room no longer notifies" : "This room notifies again";
	}
	lattice_gtk_toast(self, set ? said : error->message);
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
}

/**
 * lattice_gtk_spaces_mute_item:
 * @self: the backend
 * @id: a space or a room
 * @space: whether @id is a space
 *
 * Returns: (transfer floating): the item of a space's or a room's menu
 *   that mutes it on this device (notifications.muted_spaces,
 *   notifications.muted_rooms), or lets it notify again
 */
GtkWidget *
lattice_gtk_spaces_mute_item(
	LatticeGtkBackend *self,
	const gchar       *id,
	gboolean           space
){
	gboolean muted = space ? lattice_app_get_space_muted(self->app, id) : lattice_app_get_room_muted(self->app, id);
	GtkWidget *button = gtk_button_new_with_label(muted ? "Unmute on this device" : "Mute on this device");

	gtk_widget_add_css_class(button, "flat");
	if (GTK_IS_LABEL(gtk_button_get_child(GTK_BUTTON(button))))
		gtk_label_set_xalign(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), 0.0f);
	g_object_set_data_full(G_OBJECT(button), space ? "lattice-space-id" : "lattice-room-id", g_strdup(id), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_mute_clicked), self);
	return button;
}

/**
 * lattice_gtk_spaces_bind:
 * @self: the backend
 *
 * Follows the room list lattice_gtk_sidebar_bind() just bound (a new
 * account or the demo): the rail is rebuilt and the filter cleared.
 */
void
lattice_gtk_spaces_bind(
	LatticeGtkBackend *self
){
	Rail *r;
	const gchar *shot;

	r = rail_of(self);
	if (r == NULL || self->rooms == r->rooms)
	{
		if (r != NULL)
			rail_fill(r);
		return;
	}
	if (r->rooms != NULL)
		g_signal_handlers_disconnect_by_data(r->rooms, r);
	g_clear_object(&r->rooms);
	g_clear_pointer(&r->signature, g_free);
	g_clear_pointer(&r->pending, g_free);
	if (self->rooms != NULL)
	{
		r->rooms = g_object_ref(self->rooms);
		lattice_room_list_model_set_space(r->rooms, NULL);
		g_signal_connect_after(r->rooms, "items-changed", G_CALLBACK(on_rooms_items_changed), r);
		/* the list hides the spaces, and the rooms outside the chosen one */
		g_signal_connect_swapped(r->rooms, "spaces-changed", G_CALLBACK(rail_fill), r);
		g_signal_connect_swapped(r->rooms, "notify::total-unread", G_CALLBACK(rail_fill), r);
	}
	rail_fill(r);

	/* screenshots only: start in a space */
	shot = (g_getenv("LATTICE_SCREENSHOT") != NULL) ? g_getenv("LATTICE_SCREENSHOT_SPACE") : NULL;
	if (shot != NULL && rail_select(r, shot) &&
	    g_strcmp0(g_getenv("LATTICE_SCREENSHOT_SPACE_BROWSE"), "1") == 0)
		lattice_gtk_space_browser_show(self, shot);
}

static void
on_browse_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Rail *r;

	(void)button;
	r = user_data;
	if (r->rooms != NULL && lattice_room_list_model_get_space(r->rooms) != NULL)
		lattice_gtk_space_browser_show(r->self, lattice_room_list_model_get_space(r->rooms));
}

static void
on_new_space_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Rail *r = user_data;

	(void)button;
	lattice_gtk_create_space_show(r->self);
}

/**
 * lattice_gtk_spaces_rail_new:
 * @self: the backend
 *
 * Returns: (transfer floating): the rail (hidden until there are spaces)
 */
GtkWidget *
lattice_gtk_spaces_rail_new(
	LatticeGtkBackend *self
){
	Rail *r;
	GtkWidget *column;
	GtkWidget *scroller;
	GtkWidget *add;

	r = g_new0(Rail, 1);
	r->self = self;
	g_object_set_data_full(G_OBJECT(self), RAIL_KEY, r, rail_free);

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_widget_add_css_class(column, "lattice-space-rail");
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_widget_set_vexpand(scroller, TRUE);
	r->rail = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), r->rail);
	gtk_box_append(GTK_BOX(column), scroller);
	r->browse = gtk_button_new_from_icon_name("system-search-symbolic");
	gtk_widget_add_css_class(r->browse, "flat");
	gtk_widget_set_tooltip_text(r->browse, "Explore this space");
	gtk_widget_set_sensitive(r->browse, FALSE);
	g_signal_connect(r->browse, "clicked", G_CALLBACK(on_browse_clicked), r);
	gtk_box_append(GTK_BOX(column), r->browse);
	add = gtk_button_new_from_icon_name("list-add-symbolic");
	gtk_widget_add_css_class(add, "flat");
	gtk_widget_set_tooltip_text(add, "New space");
	g_signal_connect(add, "clicked", G_CALLBACK(on_new_space_clicked), r);
	gtk_box_append(GTK_BOX(column), add);
	gtk_widget_set_visible(column, FALSE);
	r->column = column;
	return column;
}

/* ── the space browser ───────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	gchar             *space_id;
	GtkWidget         *dialog;     /* weak */
	GtkWidget         *list;       /* GtkListBox (boxed list) */
	GtkWidget         *more;       /* "Load more" */
	GtkWidget         *status;     /* errors and the empty state */
	GtkWidget         *add_row;    /* AdwComboRow of joined rooms, or NULL */
	GtkStringList     *add_ids;    /* room ids behind add_row */
	gchar             *next;
	GCancellable      *cancel;
} Browser;

static void
browser_free(
	gpointer data
){
	Browser *b;

	b = data;
	g_cancellable_cancel(b->cancel);
	g_object_unref(b->cancel);
	g_free(b->space_id);
	g_free(b->next);
	g_clear_object(&b->add_ids);
	g_free(b);
}

static void browser_load(Browser *b, const gchar *from);

static LatticeRoom *
browser_space_room(
	Browser *b
){
	return lattice_app_get_room(b->self->app, b->space_id);
}

static void
on_joined(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *self;
	g_autofree gchar *room_id = NULL;
	g_autoptr(GError) error = NULL;

	self = user_data;
	room_id = lattice_account_room_finish(LATTICE_ACCOUNT(source), result, &error);
	if (room_id == NULL)
	{
		lattice_gtk_toast(self, error->message);
		return;
	}
	if (!lattice_gtk_sidebar_select_room(self, room_id))
	{
		g_free(self->pending_room);
		self->pending_room = g_strdup(room_id);
	}
}

static void
on_child_activate(
	GtkButton *button,
	gpointer   user_data
){
	Browser *b;
	LatticeSpaceChild *child;
	LatticeAccount *account;

	b = user_data;
	child = g_object_get_data(G_OBJECT(button), "lattice-child");
	if (lattice_space_child_get_joined(child))
	{
		/* the room list is filtered by this space: clear it if the room is elsewhere */
		if (!lattice_gtk_sidebar_select_room(b->self, lattice_space_child_get_room_id(child)))
		{
			lattice_room_list_model_set_space(b->self->rooms, NULL);
			lattice_gtk_sidebar_select_room(b->self, lattice_space_child_get_room_id(child));
		}
		if (b->dialog != NULL)
			adw_dialog_close(ADW_DIALOG(b->dialog));
		return;
	}
	account = lattice_app_get_active_account(b->self->app);
	if (account == NULL)
	{
		lattice_gtk_toast(b->self, "The offline demo cannot join rooms");
		return;
	}
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	lattice_account_join_room_via_async(account, lattice_space_child_get_room_id(child),
	                                    lattice_space_child_get_via(child), NULL, on_joined, b->self);
}

static void
on_child_remove(
	GtkButton *button,
	gpointer   user_data
){
	Browser *b;
	LatticeSpaceChild *child;

	b = user_data;
	child = g_object_get_data(G_OBJECT(button), "lattice-child");
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	lattice_room_remove_space_child_async(browser_space_room(b), lattice_space_child_get_room_id(child), NULL,
	                                      on_child_removed, b->self);
}

/* One row: avatar, name, description, Join/Open and (if allowed) Remove. */
static GtkWidget *
browser_row(
	Browser           *b,
	LatticeSpaceChild *child,
	gboolean           can_manage
){
	GtkWidget *row;
	GtkWidget *avatar;
	GtkWidget *button;
	g_autofree gchar *subtitle = NULL;
	const gchar *name;

	name = lattice_space_child_get_name(child);
	if (name == NULL)
		name = lattice_space_child_get_canonical_alias(child);
	if (name == NULL)
		name = lattice_space_child_get_room_id(child);
	row = adw_action_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), name);
	subtitle = lattice_space_child_describe(child);
	if (lattice_space_child_get_topic(child) != NULL)
	{
		g_autofree gchar *both = g_strdup_printf("%s\n%s", subtitle, lattice_space_child_get_topic(child));

		g_free(subtitle);
		subtitle = g_steal_pointer(&both);
	}
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), subtitle);
	adw_action_row_set_subtitle_lines(ADW_ACTION_ROW(row), 2);
	avatar = adw_avatar_new(32, name, TRUE);
	if (lattice_space_child_get_is_space(child))
		adw_avatar_set_icon_name(ADW_AVATAR(avatar), "view-grid-symbolic");
	lattice_gtk_media_load_avatar(b->self, avatar, lattice_space_child_get_avatar_mxc(child));
	adw_action_row_add_prefix(ADW_ACTION_ROW(row), avatar);

	button = gtk_button_new_with_label(lattice_space_child_get_joined(child) ? "Open" : "Join");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	if (!lattice_space_child_get_joined(child))
		gtk_widget_add_css_class(button, "suggested-action");
	g_object_set_data_full(G_OBJECT(button), "lattice-child", g_object_ref(child), g_object_unref);
	g_signal_connect(button, "clicked", G_CALLBACK(on_child_activate), b);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	if (can_manage && g_strcmp0(lattice_space_child_get_parent_id(child), b->space_id) == 0)
	{
		button = gtk_button_new_from_icon_name("list-remove-symbolic");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_tooltip_text(button, "Remove from this space");
		g_object_set_data_full(G_OBJECT(button), "lattice-child", g_object_ref(child), g_object_unref);
		g_signal_connect(button, "clicked", G_CALLBACK(on_child_remove), b);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	}
	return row;
}

static void
on_hierarchy(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Browser *b;
	g_autoptr(GListModel) children = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *next = NULL;
	LatticeRoom *space;
	gboolean can_manage;
	guint i;

	children = lattice_app_get_space_hierarchy_finish(LATTICE_APP(source), result, &next, &error);
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	b = user_data;
	if (children == NULL)
	{
		gtk_label_set_text(GTK_LABEL(b->status), error->message);
		gtk_widget_set_visible(b->status, TRUE);
		return;
	}
	space = browser_space_room(b);
	can_manage = space != NULL && lattice_app_get_active_account(b->self->app) != NULL &&
	             lattice_room_can(space, LATTICE_ROOM_PERMISSION_MANAGE_SPACE);
	for (i = 0; i < g_list_model_get_n_items(children); i++)
	{
		g_autoptr(LatticeSpaceChild) child = g_list_model_get_item(children, i);

		gtk_list_box_append(GTK_LIST_BOX(b->list), browser_row(b, child, can_manage));
	}
	g_free(b->next);
	b->next = g_steal_pointer(&next);
	gtk_widget_set_visible(b->more, b->next != NULL);
	gtk_widget_set_visible(b->status, gtk_widget_get_first_child(b->list) == NULL);
	if (gtk_widget_get_first_child(b->list) == NULL)
		gtk_label_set_text(GTK_LABEL(b->status), "This space has no rooms yet");
}

static void
browser_load(
	Browser     *b,
	const gchar *from
){
	lattice_app_get_space_hierarchy_async(b->self->app, b->space_id, from, 50, b->cancel, on_hierarchy, b);
}

static void
on_more(
	GtkButton *button,
	gpointer   user_data
){
	Browser *b;

	(void)button;
	b = user_data;
	if (b->next != NULL)
		browser_load(b, b->next);
}

static void
on_add(
	GtkButton *button,
	gpointer   user_data
){
	Browser *b;
	guint selected;

	(void)button;
	b = user_data;
	selected = adw_combo_row_get_selected(ADW_COMBO_ROW(b->add_row));
	if (selected == GTK_INVALID_LIST_POSITION || selected >= g_list_model_get_n_items(G_LIST_MODEL(b->add_ids)))
		return;
	lattice_room_add_space_child_async(browser_space_room(b), gtk_string_list_get_string(b->add_ids, selected),
	                                   NULL, FALSE, NULL, on_child_added, b->self);
}

/* "Add a room": the joined rooms, chats and spaces the space does not list yet. */
static GtkWidget *
add_group(
	Browser *b
){
	GtkWidget *group;
	GtkWidget *button;
	g_autoptr(GtkStringList) names = NULL;
	g_auto(GStrv) children = NULL;
	g_autoptr(GListModel) all = NULL;
	guint i;

	children = lattice_room_get_space_children(browser_space_room(b));
	names = gtk_string_list_new(NULL);
	b->add_ids = gtk_string_list_new(NULL);
	all = lattice_room_list_model_list_rooms(b->self->rooms);
	for (i = 0; i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(all, i);
		const gchar *id = lattice_room_list_item_get_room_id(item);

		if ((lattice_room_list_item_get_flags(item) & (LATTICE_ROOM_FLAGS_INVITE | LATTICE_ROOM_FLAGS_SMART_FOLDER)) ||
		    g_strcmp0(id, b->space_id) == 0 || g_strv_contains((const gchar * const *)children, id))
			continue;
		gtk_string_list_append(names, lattice_room_list_item_get_name(item));
		gtk_string_list_append(b->add_ids, id);
	}

	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Add a room");
	b->add_row = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(b->add_row), "Room");
	adw_combo_row_set_model(ADW_COMBO_ROW(b->add_row), G_LIST_MODEL(names));
	button = gtk_button_new_with_label("Add");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_sensitive(button, g_list_model_get_n_items(G_LIST_MODEL(names)) > 0);
	g_signal_connect(button, "clicked", G_CALLBACK(on_add), b);
	adw_action_row_add_suffix(ADW_ACTION_ROW(b->add_row), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), b->add_row);
	return group;
}

/**
 * lattice_gtk_space_browser_show:
 * @self: the backend
 * @space_id: the space
 *
 * The space's rooms and sub-spaces, joined or not.
 */
void
lattice_gtk_space_browser_show(
	LatticeGtkBackend *self,
	const gchar       *space_id
){
	Browser *b;
	LatticeRoom *space;
	GtkWidget *toolbar;
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *clamp;
	GtkWidget *box;
	GtkWidget *scroller;

	space = lattice_app_get_room(self->app, space_id);
	if (space != NULL && lattice_gtk_room_wait(self, space, lattice_gtk_space_browser_show))
		return;
	b = g_new0(Browser, 1);
	b->self = self;
	b->space_id = g_strdup(space_id);
	b->cancel = g_cancellable_new();
	b->dialog = GTK_WIDGET(adw_dialog_new());
	adw_dialog_set_title(ADW_DIALOG(b->dialog), space != NULL ? lattice_room_get_display_name(space) : "Space");
	adw_dialog_set_content_width(ADW_DIALOG(b->dialog), 560);
	adw_dialog_set_content_height(ADW_DIALOG(b->dialog), 620);
	g_object_set_data_full(G_OBJECT(b->dialog), "lattice-browser", b, browser_free);
	g_object_add_weak_pointer(G_OBJECT(b->dialog), (gpointer *)&b->dialog);

	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	gtk_widget_set_margin_top(box, 12);
	gtk_widget_set_margin_bottom(box, 24);
	gtk_widget_set_margin_start(box, 12);
	gtk_widget_set_margin_end(box, 12);
	if (space != NULL && lattice_room_get_topic(space) != NULL)
	{
		GtkWidget *topic = gtk_label_new(lattice_room_get_topic(space));

		gtk_label_set_wrap(GTK_LABEL(topic), TRUE);
		gtk_label_set_wrap_mode(GTK_LABEL(topic), PANGO_WRAP_WORD_CHAR);
		gtk_label_set_xalign(GTK_LABEL(topic), 0.0f);
		gtk_widget_add_css_class(topic, "dim-label");
		gtk_box_append(GTK_BOX(box), topic);
	}
	b->list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(b->list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(b->list, "boxed-list");
	gtk_widget_set_valign(b->list, GTK_ALIGN_START);
	gtk_box_append(GTK_BOX(box), b->list);
	b->status = gtk_label_new("Loading\xe2\x80\xa6");
	gtk_widget_add_css_class(b->status, "dim-label");
	gtk_box_append(GTK_BOX(box), b->status);
	b->more = gtk_button_new_with_label("Load more");
	gtk_widget_set_halign(b->more, GTK_ALIGN_CENTER);
	gtk_widget_set_visible(b->more, FALSE);
	g_signal_connect(b->more, "clicked", G_CALLBACK(on_more), b);
	gtk_box_append(GTK_BOX(box), b->more);
	if (space != NULL && lattice_app_get_active_account(self->app) != NULL &&
	    lattice_room_can(space, LATTICE_ROOM_PERMISSION_MANAGE_SPACE))
	{
		group = add_group(b);
		gtk_box_append(GTK_BOX(box), group);
	}
	page = box;
	clamp = adw_clamp_new();
	adw_clamp_set_child(ADW_CLAMP(clamp), page);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroller);
	adw_dialog_set_child(ADW_DIALOG(b->dialog), toolbar);
	browser_load(b, NULL);
	adw_dialog_present(ADW_DIALOG(b->dialog), self->window);
}

/**
 * lattice_gtk_spaces_command:
 * @self: the backend
 * @argument: a space's name or id, or "all"
 *
 * /space: chooses a space in the rail (the room list follows).
 */
void
lattice_gtk_spaces_command(
	LatticeGtkBackend *self,
	const gchar       *argument
){
	Rail *r;
	g_autoptr(GListModel) spaces = NULL;
	g_autofree gchar *want = NULL;
	guint i;

	r = rail_of(self);
	if (r == NULL || r->rooms == NULL)
		return;
	want = g_strstrip(g_strdup(argument != NULL ? argument : ""));
	if (*want == '\0' || g_ascii_strcasecmp(want, "all") == 0)
	{
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(r->all), TRUE);
		return;
	}
	spaces = lattice_room_list_model_list_spaces(r->rooms);
	for (i = 0; i < g_list_model_get_n_items(spaces); i++)
	{
		g_autoptr(LatticeRoomListItem) item = g_list_model_get_item(spaces, i);

		if (g_strcmp0(lattice_room_list_item_get_room_id(item), want) == 0 ||
		    g_ascii_strcasecmp(lattice_room_list_item_get_name(item), want) == 0)
		{
			rail_select(r, lattice_room_list_item_get_room_id(item));
			return;
		}
	}
	lattice_gtk_toast(self, "No such space");
}
