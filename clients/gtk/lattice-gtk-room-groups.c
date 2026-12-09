/* lattice-gtk-room-groups.c - the room list's groups in GTK
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The library sorts the room list by group and says where each group
 * starts and ends (lattice_room_list_model_get_section(),
 * lattice-room-group.c has the rules).  This file draws that:
 *
 *   - LatticeGtkRoomSections: the room list as a GtkSectionModel, a thin
 *     pass-through over LatticeRoomListModel (the library has no GTK), so
 *     the list view draws a header over each group;
 *   - the headers: the group's name; right-click (or a long press) for
 *     Move up, Move down, and Rename… and Delete… on the user's groups;
 *   - "Move to" in a room's right-click menu: every group but its own, No
 *     group, New group….
 *
 * Every change goes through the library (lattice_app_set_room_group() and
 * friends), which tags the room on the server and stores the order with
 * the account; errors are toasts.
 */

#include "lattice-gtk-private.h"

/* ── the section model ───────────────────────────────────────────────── */

#define LATTICE_GTK_TYPE_ROOM_SECTIONS (lattice_gtk_room_sections_get_type())
G_DECLARE_FINAL_TYPE(LatticeGtkRoomSections, lattice_gtk_room_sections, LATTICE_GTK, ROOM_SECTIONS, GObject)

struct _LatticeGtkRoomSections
{
	GObject               parent_instance;

	LatticeRoomListModel *rooms;
	gulong                items_id;
	gulong                groups_id;
};

static void lattice_gtk_room_sections_list_init(GListModelInterface *iface);
static void lattice_gtk_room_sections_section_init(GtkSectionModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeGtkRoomSections, lattice_gtk_room_sections, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, lattice_gtk_room_sections_list_init)
                              G_IMPLEMENT_INTERFACE(GTK_TYPE_SECTION_MODEL, lattice_gtk_room_sections_section_init))

static GType
sections_get_item_type(
	GListModel *list
){
	(void)list;
	return LATTICE_TYPE_ROOM_LIST_ITEM;
}

static guint
sections_get_n_items(
	GListModel *list
){
	return g_list_model_get_n_items(G_LIST_MODEL(LATTICE_GTK_ROOM_SECTIONS(list)->rooms));
}

static gpointer
sections_get_item(
	GListModel *list,
	guint       position
){
	return g_list_model_get_item(G_LIST_MODEL(LATTICE_GTK_ROOM_SECTIONS(list)->rooms), position);
}

static void
lattice_gtk_room_sections_list_init(
	GListModelInterface *iface
){
	iface->get_item_type = sections_get_item_type;
	iface->get_n_items = sections_get_n_items;
	iface->get_item = sections_get_item;
}

/* GtkSectionModel: past the end, one range from the end to G_MAXUINT. */
static void
sections_get_section(
	GtkSectionModel *model,
	guint            position,
	guint           *out_start,
	guint           *out_end
){
	LatticeGtkRoomSections *self = LATTICE_GTK_ROOM_SECTIONS(model);
	guint n = g_list_model_get_n_items(G_LIST_MODEL(self->rooms));

	if (position >= n)
	{
		*out_start = n;
		*out_end = G_MAXUINT;
		return;
	}
	lattice_room_list_model_get_section(self->rooms, position, out_start, out_end);
}

static void
lattice_gtk_room_sections_section_init(
	GtkSectionModelInterface *iface
){
	iface->get_section = sections_get_section;
}

static void
on_rooms_items_changed(
	GListModel *list,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)list;
	g_list_model_items_changed(G_LIST_MODEL(user_data), position, removed, added);
}

/* The groups changed (order, a group appeared): every header may differ. */
static void
on_rooms_groups_changed(
	LatticeRoomListModel *rooms,
	gpointer              user_data
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(rooms));

	if (n > 0)
		gtk_section_model_sections_changed(GTK_SECTION_MODEL(user_data), 0, n);
}

static void
lattice_gtk_room_sections_dispose(
	GObject *object
){
	LatticeGtkRoomSections *self = LATTICE_GTK_ROOM_SECTIONS(object);

	if (self->rooms != NULL)
	{
		g_clear_signal_handler(&self->items_id, self->rooms);
		g_clear_signal_handler(&self->groups_id, self->rooms);
	}
	g_clear_object(&self->rooms);
	G_OBJECT_CLASS(lattice_gtk_room_sections_parent_class)->dispose(object);
}

static void
lattice_gtk_room_sections_class_init(
	LatticeGtkRoomSectionsClass *klass
){
	G_OBJECT_CLASS(klass)->dispose = lattice_gtk_room_sections_dispose;
}

static void
lattice_gtk_room_sections_init(
	LatticeGtkRoomSections *self
){
	(void)self;
}

/**
 * lattice_gtk_room_sections_new:
 * @rooms: the room list
 *
 * Returns: (transfer full): @rooms as a #GtkSectionModel (a #GListModel
 *   of the same items, in the same order)
 */
GListModel *
lattice_gtk_room_sections_new(
	LatticeRoomListModel *rooms
){
	LatticeGtkRoomSections *self = g_object_new(LATTICE_GTK_TYPE_ROOM_SECTIONS, NULL);

	self->rooms = g_object_ref(rooms);
	self->items_id = g_signal_connect(rooms, "items-changed", G_CALLBACK(on_rooms_items_changed), self);
	self->groups_id = g_signal_connect(rooms, "groups-changed", G_CALLBACK(on_rooms_groups_changed), self);
	return G_LIST_MODEL(self);
}

/* ── menus ───────────────────────────────────────────────────────────── */

/* Removes a closed popover from its anchor once its click is handled. */
static gboolean
popover_unparent(
	gpointer user_data
){
	gtk_widget_unparent(GTK_WIDGET(user_data));
	return G_SOURCE_REMOVE;
}

static void
on_popover_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	(void)user_data;
	g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, popover_unparent, g_object_ref(popover), g_object_unref);
}

/* A menu at the pointer on @anchor; its items go in the returned box. */
static GtkWidget *
menu_at(
	GtkWidget *anchor,
	gdouble    x,
	gdouble    y
){
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GdkRectangle at = { (gint)x, (gint)y, 1, 1 };

	gtk_popover_set_has_arrow(GTK_POPOVER(popover), FALSE);
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &at);
	gtk_widget_add_css_class(popover, "menu");
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_widget_set_parent(popover, anchor);
	g_signal_connect(popover, "closed", G_CALLBACK(on_popover_closed), NULL);
	return box;
}

/* A flat menu button with @label, calling @callback with @self. */
static GtkWidget *
menu_item(
	GtkWidget         *box,
	const gchar       *label,
	GCallback          callback,
	LatticeGtkBackend *self
){
	GtkWidget *button = gtk_button_new_with_label(label);
	GtkWidget *child = gtk_button_get_child(GTK_BUTTON(button));

	gtk_widget_add_css_class(button, "flat");
	if (GTK_IS_LABEL(child))
		gtk_label_set_xalign(GTK_LABEL(child), 0.0f);
	g_signal_connect(button, "clicked", callback, self);
	gtk_box_append(GTK_BOX(box), button);
	return button;
}

static void
popdown_from(
	GtkWidget *widget
){
	GtkWidget *popover = gtk_widget_get_ancestor(widget, GTK_TYPE_POPOVER);

	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
}

/* ── naming a group ──────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *self;
	gchar             *room_id;   /* new: the room to move into it, or NULL */
	gchar             *group_id;  /* rename/delete: the group */
	GtkWidget         *entry;
} GroupJob;

static void
group_job_free(
	gpointer data
){
	GroupJob *job = data;

	g_free(job->room_id);
	g_free(job->group_id);
	g_free(job);
}

static void
on_name_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	GroupJob *job = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *id = NULL;
	const gchar *name;

	(void)dialog;
	if (g_strcmp0(response, "ok") != 0)
		return;
	name = gtk_editable_get_text(GTK_EDITABLE(job->entry));
	if (job->group_id != NULL)
		id = lattice_app_rename_room_group(job->self->app, job->group_id, name, &error);
	else
	{
		id = lattice_app_add_room_group(job->self->app, name, &error);
		if (id != NULL && job->room_id != NULL &&
		    !lattice_app_set_room_group(job->self->app, job->room_id, id, &error))
			g_clear_pointer(&id, g_free);
	}
	if (id == NULL)
		lattice_gtk_toast(job->self, error != NULL ? error->message : "That did not work");
}

/* "New group…" (for @room_id) or "Rename…" (@group_id): asks for a name. */
static void
name_dialog(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *group_id
){
	AdwDialog *dialog;
	GroupJob *job = g_new0(GroupJob, 1);
	g_autofree gchar *old = (group_id != NULL) ? lattice_room_group_name_for_id(group_id) : NULL;

	job->self = self;
	job->room_id = g_strdup(room_id);
	job->group_id = g_strdup(group_id);
	dialog = adw_alert_dialog_new(group_id != NULL ? "Rename group" : "New group",
	                              group_id != NULL ? "Its rooms stay in it."
	                                               : "A group of your own in the room list, on every device of "
	                                                 "this account.");
	job->entry = gtk_entry_new();
	gtk_entry_set_activates_default(GTK_ENTRY(job->entry), TRUE);
	gtk_entry_set_max_length(GTK_ENTRY(job->entry), LATTICE_ROOM_GROUP_MAX_NAME_CHARS);
	gtk_entry_set_placeholder_text(GTK_ENTRY(job->entry), "Name, e.g. Work");
	if (old != NULL)
		gtk_editable_set_text(GTK_EDITABLE(job->entry), old);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), job->entry);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel",
	                               "ok", group_id != NULL ? "Rename" : "Create", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "ok", ADW_RESPONSE_SUGGESTED);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "ok");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-group-job", job, group_job_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_name_response), job);
	adw_dialog_present(dialog, self->window);
	gtk_widget_grab_focus(job->entry);
}

static void
on_delete_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	GroupJob *job = user_data;
	g_autoptr(GError) error = NULL;

	(void)dialog;
	if (g_strcmp0(response, "delete") == 0 &&
	    !lattice_app_remove_room_group(job->self->app, job->group_id, &error))
		lattice_gtk_toast(job->self, error->message);
}

static void
delete_dialog(
	LatticeGtkBackend *self,
	const gchar       *group_id
){
	AdwDialog *dialog;
	GroupJob *job = g_new0(GroupJob, 1);
	g_autofree gchar *name = lattice_room_group_name_for_id(group_id);
	g_autofree gchar *title = g_strdup_printf("Delete \xe2\x80\x9c%s\xe2\x80\x9d?", name);

	job->self = self;
	job->group_id = g_strdup(group_id);
	dialog = adw_alert_dialog_new(title, "Its rooms go back to People or Rooms. No room is left.");
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "delete", "Delete", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "delete", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-group-job", job, group_job_free);
	g_signal_connect(dialog, "response", G_CALLBACK(on_delete_response), job);
	adw_dialog_present(dialog, self->window);
}

/* ── "Move to" in a room's menu ──────────────────────────────────────── */

static void
on_move_to(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *room_id = g_object_get_data(G_OBJECT(button), "lattice-room-id");
	const gchar *group_id = g_object_get_data(G_OBJECT(button), "lattice-group-id");

	popdown_from(GTK_WIDGET(button));
	if (!lattice_app_set_room_group(self->app, room_id, group_id, &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_new_group(
	GtkButton *button,
	gpointer   user_data
){
	g_autofree gchar *room_id = g_strdup(g_object_get_data(G_OBJECT(button), "lattice-room-id"));

	popdown_from(GTK_WIDGET(button));
	name_dialog(user_data, room_id, NULL);
}

/**
 * lattice_gtk_room_groups_fill_room_menu:
 * @self: the backend
 * @box: a room's menu
 * @room_id: the room
 *
 * Appends "Move to": every group but the room's own, "No group" when it
 * is in one, and "New group…".  Nothing for an invitation.
 */
void
lattice_gtk_room_groups_fill_room_menu(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *room_id
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	g_autoptr(GListModel) groups = NULL;
	const gchar *current;
	GtkWidget *title;
	GtkWidget *button;
	guint i;

	current = (rooms != NULL) ? lattice_room_list_model_get_group_id(rooms, room_id) : NULL;
	if (current == NULL || g_strcmp0(current, LATTICE_ROOM_GROUP_INVITES) == 0)
		return;
	gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
	title = gtk_label_new("Move to");
	gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
	gtk_widget_add_css_class(title, "dim-label");
	gtk_widget_add_css_class(title, "caption-heading");
	gtk_widget_set_margin_start(title, 12);
	gtk_widget_set_margin_top(title, 6);
	gtk_widget_set_margin_bottom(title, 3);
	gtk_box_append(GTK_BOX(box), title);
	groups = lattice_room_list_model_list_groups(rooms);
	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);
		LatticeRoomGroupKind kind = lattice_room_group_get_kind(group);

		/* People and Rooms are where a room in no group is: "No group" */
		if (kind == LATTICE_ROOM_GROUP_KIND_PEOPLE || kind == LATTICE_ROOM_GROUP_KIND_ROOMS ||
		    g_strcmp0(lattice_room_group_get_id(group), current) == 0)
			continue;
		button = menu_item(box, lattice_room_group_get_name(group), G_CALLBACK(on_move_to), self);
		g_object_set_data_full(G_OBJECT(button), "lattice-room-id", g_strdup(room_id), g_free);
		g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(lattice_room_group_get_id(group)),
		                       g_free);
	}
	if (g_strcmp0(current, LATTICE_ROOM_GROUP_PEOPLE) != 0 && g_strcmp0(current, LATTICE_ROOM_GROUP_ROOMS) != 0)
	{
		button = menu_item(box, "No group", G_CALLBACK(on_move_to), self);
		g_object_set_data_full(G_OBJECT(button), "lattice-room-id", g_strdup(room_id), g_free);
	}
	button = menu_item(box, "New group\xe2\x80\xa6", G_CALLBACK(on_new_group), self);
	g_object_set_data_full(G_OBJECT(button), "lattice-room-id", g_strdup(room_id), g_free);
}

/* ── the headers ─────────────────────────────────────────────────────── */

static void
on_group_up_down(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	popdown_from(GTK_WIDGET(button));
	if (!lattice_app_move_room_group(self->app, g_object_get_data(G_OBJECT(button), "lattice-group-id"),
	                                 GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "lattice-delta")), &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_group_rename(
	GtkButton *button,
	gpointer   user_data
){
	g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(button), "lattice-group-id"));

	popdown_from(GTK_WIDGET(button));
	name_dialog(user_data, NULL, id);
}

static void
on_group_delete(
	GtkButton *button,
	gpointer   user_data
){
	g_autofree gchar *id = g_strdup(g_object_get_data(G_OBJECT(button), "lattice-group-id"));

	popdown_from(GTK_WIDGET(button));
	delete_dialog(user_data, id);
}

/* A header's menu: up, down, and rename/delete for the user's groups. */
static void
header_menu_show(
	LatticeGtkBackend *self,
	GtkWidget         *header,
	gdouble            x,
	gdouble            y
){
	const gchar *id = g_object_get_data(G_OBJECT(header), "lattice-group-id");
	const gchar * const *order;
	GtkWidget *box;
	GtkWidget *button;
	guint n;
	gint at = -1;
	guint i;

	if (id == NULL || g_strcmp0(id, LATTICE_ROOM_GROUP_INVITES) == 0 || lattice_app_get_rooms(self->app) == NULL)
		return;
	order = lattice_room_list_model_get_group_order(lattice_app_get_rooms(self->app));
	n = g_strv_length((gchar **)order);
	for (i = 0; i < n; i++)
		if (g_strcmp0(order[i], id) == 0)
			at = (gint)i;
	box = menu_at(header, x, y);
	button = menu_item(box, "Move up", G_CALLBACK(on_group_up_down), self);
	gtk_widget_set_sensitive(button, at != 0);
	g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
	g_object_set_data(G_OBJECT(button), "lattice-delta", GINT_TO_POINTER(-1));
	button = menu_item(box, "Move down", G_CALLBACK(on_group_up_down), self);
	gtk_widget_set_sensitive(button, at < 0 || at + 1 < (gint)n);
	g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
	g_object_set_data(G_OBJECT(button), "lattice-delta", GINT_TO_POINTER(1));
	if (lattice_room_group_kind_for_id(id) == LATTICE_ROOM_GROUP_KIND_CUSTOM)
	{
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
		button = menu_item(box, "Rename\xe2\x80\xa6", G_CALLBACK(on_group_rename), self);
		g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
		button = menu_item(box, "Delete group\xe2\x80\xa6", G_CALLBACK(on_group_delete), self);
		gtk_widget_add_css_class(button, "error");
		g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
	}
	gtk_popover_popup(GTK_POPOVER(gtk_widget_get_ancestor(box, GTK_TYPE_POPOVER)));
}

static void
on_header_click(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	(void)n_press;
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	header_menu_show(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)), x, y);
}

static void
on_header_long_press(
	GtkGestureLongPress *gesture,
	gdouble              x,
	gdouble              y,
	gpointer             user_data
){
	header_menu_show(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)), x, y);
}

static void
on_header_setup(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkWidget *label = gtk_label_new(NULL);
	GtkGesture *click = gtk_gesture_click_new();
	GtkGesture *press = gtk_gesture_long_press_new();

	(void)factory;
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_add_css_class(label, "lattice-room-group-header");
	gtk_widget_add_css_class(label, "caption-heading");
	gtk_widget_add_css_class(label, "dim-label");
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
	g_signal_connect(click, "pressed", G_CALLBACK(on_header_click), user_data);
	gtk_widget_add_controller(label, GTK_EVENT_CONTROLLER(click));
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(press), TRUE);
	g_signal_connect(press, "pressed", G_CALLBACK(on_header_long_press), user_data);
	gtk_widget_add_controller(label, GTK_EVENT_CONTROLLER(press));
	gtk_list_header_set_child(GTK_LIST_HEADER(object), label);
}

/* A header names the group of the first room under it. */
static void
on_header_bind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *label = gtk_list_header_get_child(GTK_LIST_HEADER(object));
	LatticeRoomListItem *item = gtk_list_header_get_item(GTK_LIST_HEADER(object));
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	const gchar *id = NULL;
	g_autofree gchar *name = NULL;

	(void)factory;
	if (item != NULL && rooms != NULL)
		id = lattice_room_list_model_get_group_id(rooms, lattice_room_list_item_get_room_id(item));
	name = lattice_room_group_name_for_id(id);
	gtk_label_set_text(GTK_LABEL(label), name);
	g_object_set_data_full(G_OBJECT(label), "lattice-group-id", g_strdup(id), g_free);
	gtk_widget_set_tooltip_text(label, id != NULL && g_strcmp0(id, LATTICE_ROOM_GROUP_INVITES) != 0
	                                   ? "Right-click to move, rename or delete the group" : NULL);
}

/**
 * lattice_gtk_room_groups_header_factory:
 * @self: the backend
 *
 * Returns: (transfer full): the factory of the room list's group headers
 */
GtkListItemFactory *
lattice_gtk_room_groups_header_factory(
	LatticeGtkBackend *self
){
	GtkListItemFactory *factory = gtk_signal_list_item_factory_new();

	g_signal_connect(factory, "setup", G_CALLBACK(on_header_setup), self);
	g_signal_connect(factory, "bind", G_CALLBACK(on_header_bind), self);
	return factory;
}
