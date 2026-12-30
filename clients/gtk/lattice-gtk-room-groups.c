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
 *   - group rows: each group as a row with an arrow and its name; a click
 *     collapses or expands it (lattice_app_set_room_group_collapsed()), a
 *     collapsed one shows how many rooms it holds and a badge for the
 *     unread; right-click (or a long press) for Collapse/Expand, Move up,
 *     Move down, and Rename… and Delete… on the user's groups.  A GtkListView
 *     draws a header only over a section that has rows, so a collapsed
 *     group's row is stacked over the next shown group's header, and the
 *     collapsed groups after the last shown one go in a footer under the
 *     list;
 *   - "Move to" in a room's right-click menu: every group but its own, No
 *     group, New group…;
 *   - dragging: a room row drags (as its LatticeRoomListItem, inside the
 *     window) onto a group row or onto a room of another group, and moves
 *     there.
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
	gtk_popover_set_child(GTK_POPOVER(popover),
	                      lattice_gtk_touch_menu_child(GTK_WIDGET(gtk_widget_get_root(anchor)), box));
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

static void
on_group_toggle_menu(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *id = g_object_get_data(G_OBJECT(button), "lattice-group-id");
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);

	popdown_from(GTK_WIDGET(button));
	if (rooms != NULL &&
	    !lattice_app_set_room_group_collapsed(self->app, id, !lattice_room_list_model_get_group_collapsed(rooms, id),
	                                          &error))
		lattice_gtk_toast(self, error->message);
}

static void
on_new_smart_folder(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;

	popdown_from(GTK_WIDGET(button));
	if (self->commands != NULL)
		lattice_gtk_run_command(self, "smart-folder-new");
}

/* A group's menu: collapse or expand, up, down, and rename/delete for the
 * user's groups (invitations: collapse or expand only; smart folders:
 * collapse or expand, and a new one). */
static void
header_menu_show(
	LatticeGtkBackend *self,
	GtkWidget         *header,
	gdouble            x,
	gdouble            y
){
	const gchar *id = g_object_get_data(G_OBJECT(header), "lattice-group-id");
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	const gchar * const *order;
	GtkWidget *box;
	GtkWidget *button;
	guint n;
	gint at = -1;
	guint i;

	if (id == NULL || rooms == NULL)
		return;
	box = menu_at(header, x, y);
	button = menu_item(box, lattice_room_list_model_get_group_collapsed(rooms, id) ? "Expand" : "Collapse",
	                   G_CALLBACK(on_group_toggle_menu), self);
	g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
	/* the smart folders: a new one from a query (the minibuffer asks) */
	if (g_strcmp0(id, LATTICE_ROOM_GROUP_SMART_FOLDERS) == 0)
	{
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
		menu_item(box, "New smart folder\xe2\x80\xa6", G_CALLBACK(on_new_smart_folder), self);
	}
	else if (g_strcmp0(id, LATTICE_ROOM_GROUP_INVITES) != 0)
	{
		order = lattice_room_list_model_get_group_order(rooms);
		n = g_strv_length((gchar **)order);
		for (i = 0; i < n; i++)
			if (g_strcmp0(order[i], id) == 0)
				at = (gint)i;
		gtk_box_append(GTK_BOX(box), gtk_separator_new(GTK_ORIENTATION_HORIZONTAL));
		button = menu_item(box, "Move up", G_CALLBACK(on_group_up_down), self);
		gtk_widget_set_sensitive(button, at != 0);
		g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
		g_object_set_data(G_OBJECT(button), "lattice-delta", GINT_TO_POINTER(-1));
		button = menu_item(box, "Move down", G_CALLBACK(on_group_up_down), self);
		gtk_widget_set_sensitive(button, at < 0 || at + 1 < (gint)n);
		g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
		g_object_set_data(G_OBJECT(button), "lattice-delta", GINT_TO_POINTER(1));
	}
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
	/* claimed: letting go does not collapse the group as well */
	gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
	header_menu_show(user_data, gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture)), x, y);
}

/* ── dragging rooms between groups ───────────────────────────────────── */

/*
 * lattice_gtk_room_groups_drop:
 *
 * A room dropped on a group (a header, a collapsed group, a room of the
 * group): moved there through the library.  Dropping on People or Rooms
 * takes it out of its group; the library refuses the wrong kind (a room
 * on People, a direct chat on Rooms) with a message.
 *
 * Returns: whether the room moved
 */
gboolean
lattice_gtk_room_groups_drop(
	LatticeGtkBackend *self,
	const gchar       *room_id,
	const gchar       *group_id
){
	g_autoptr(GError) error = NULL;
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);

	if (room_id == NULL || group_id == NULL || rooms == NULL ||
	    g_strcmp0(lattice_room_list_model_get_group_id(rooms, room_id), group_id) == 0)
		return FALSE;
	if (g_strcmp0(group_id, LATTICE_ROOM_GROUP_INVITES) == 0)
	{
		lattice_gtk_toast(self, "Rooms cannot be put with the invitations");
		return FALSE;
	}
	if (!lattice_app_set_room_group(self->app, room_id, group_id, &error))
	{
		lattice_gtk_toast(self, error->message);
		return FALSE;
	}
	return TRUE;
}

/* A room on a group's row: the group is the row's "lattice-group-id". */
static gboolean
on_group_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target));
	LatticeRoomListItem *item = g_value_get_object(value);

	(void)x;
	(void)y;
	return item != NULL &&
	       lattice_gtk_room_groups_drop(user_data, lattice_room_list_item_get_room_id(item),
	                                    g_object_get_data(G_OBJECT(widget), "lattice-group-id"));
}

/* A room on a room: into the target room's group. */
static gboolean
on_room_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *widget = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(target));
	LatticeRoomListItem *item = g_value_get_object(value);
	const gchar *onto = g_object_get_data(G_OBJECT(widget), "lattice-room-id");
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);

	(void)x;
	(void)y;
	if (item == NULL || onto == NULL || rooms == NULL ||
	    g_strcmp0(onto, lattice_room_list_item_get_room_id(item)) == 0)
		return FALSE;
	return lattice_gtk_room_groups_drop(self, lattice_room_list_item_get_room_id(item),
	                                    lattice_room_list_model_get_group_id(rooms, onto));
}

/* Rooms (a LatticeRoomListItem, a drag inside the window) drop on @widget. */
static void
add_room_drop(
	LatticeGtkBackend *self,
	GtkWidget         *widget,
	GCallback          callback
){
	GtkDropTarget *target = gtk_drop_target_new(LATTICE_TYPE_ROOM_LIST_ITEM, GDK_ACTION_MOVE);

	g_signal_connect(target, "drop", callback, self);
	gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(target));
}

static GdkContentProvider *
on_drag_prepare(
	GtkDragSource *source,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	LatticeGtkBackend *self = user_data;
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
	const gchar *room_id = g_object_get_data(G_OBJECT(row), "lattice-room-id");
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	LatticeRoomListItem *item = (rooms != NULL) ? lattice_room_list_model_lookup(rooms, room_id) : NULL;

	(void)x;
	(void)y;
	/* a finger scrolls the list, and moves a room from its menu */
	if (lattice_gtk_gesture_is_touch(GTK_GESTURE(source)))
		return NULL;
	/* invitations are accepted or declined, not moved */
	if (item == NULL || (lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE))
		return NULL;
	return gdk_content_provider_new_typed(LATTICE_TYPE_ROOM_LIST_ITEM, item);
}

static void
on_drag_begin(
	GtkDragSource *source,
	GdkDrag       *drag,
	gpointer       user_data
){
	GtkWidget *row = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(source));
	g_autoptr(GdkPaintable) icon = gtk_widget_paintable_new(row);

	(void)drag;
	(void)user_data;
	gtk_drag_source_set_icon(source, icon, gtk_widget_get_width(row) / 2, gtk_widget_get_height(row) / 2);
}

/**
 * lattice_gtk_room_groups_add_row_dnd:
 * @self: the backend
 * @row: a room row (its "lattice-room-id" set when bound)
 *
 * The row can be dragged to another group, and a room dropped on it goes
 * to its group.
 */
void
lattice_gtk_room_groups_add_row_dnd(
	LatticeGtkBackend *self,
	GtkWidget         *row
){
	GtkDragSource *source = gtk_drag_source_new();

	gtk_drag_source_set_actions(source, GDK_ACTION_MOVE);
	g_signal_connect(source, "prepare", G_CALLBACK(on_drag_prepare), self);
	g_signal_connect(source, "drag-begin", G_CALLBACK(on_drag_begin), self);
	gtk_widget_add_controller(row, GTK_EVENT_CONTROLLER(source));
	add_room_drop(self, row, G_CALLBACK(on_room_drop));
}

/* ── group rows: headers, collapsed groups, the footer ───────────────── */

static void
on_group_row_clicked(
	GtkButton *button,
	gpointer   user_data
){
	LatticeGtkBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *id = g_object_get_data(G_OBJECT(button), "lattice-group-id");
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);

	if (rooms != NULL &&
	    !lattice_app_set_room_group_collapsed(self->app, id, !lattice_room_list_model_get_group_collapsed(rooms, id),
	                                          &error))
		lattice_gtk_toast(self, error->message);
}

/*
 * group_row:
 *
 * One group as a row: an arrow (down when open, right when collapsed),
 * the name and, collapsed, how many rooms it holds and a badge for those
 * with something unread (red with a mention).  A click collapses or
 * expands; right-click is the group's menu; a room dropped on it moves
 * there.
 */
static GtkWidget *
group_row(
	LatticeGtkBackend *self,
	const gchar       *id
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	gboolean folded = rooms != NULL && lattice_room_list_model_get_group_folded(rooms, id);
	GtkWidget *button = gtk_button_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *label;
	GtkGesture *click = gtk_gesture_click_new();
	GtkGesture *press = gtk_gesture_long_press_new();
	g_autofree gchar *name = lattice_room_group_name_for_id(id);
	g_autofree gchar *tooltip = NULL;

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "lattice-room-group-row");
	gtk_box_append(GTK_BOX(box), gtk_image_new_from_icon_name(folded ? "pan-end-symbolic" : "pan-down-symbolic"));
	label = gtk_label_new(name);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_widget_set_hexpand(label, TRUE);
	gtk_widget_add_css_class(label, "lattice-room-group-header");
	gtk_widget_add_css_class(label, "caption-heading");
	gtk_box_append(GTK_BOX(box), label);
	if (folded)
	{
		guint n = 0;
		guint unread = 0;
		guint highlights = 0;
		g_autofree gchar *count = NULL;

		lattice_room_list_model_get_group_summary(rooms, id, &n, &unread, &highlights);
		count = g_strdup_printf("%u", n);
		label = gtk_label_new(count);
		gtk_widget_add_css_class(label, "dim-label");
		gtk_widget_add_css_class(label, "caption");
		gtk_box_append(GTK_BOX(box), label);
		if (unread > 0)
		{
			g_autofree gchar *badge = g_strdup_printf("%u", unread);

			label = gtk_label_new(badge);
			gtk_widget_add_css_class(label, "lattice-unread-badge");
			gtk_widget_set_valign(label, GTK_ALIGN_CENTER);
			if (highlights > 0)
				gtk_widget_add_css_class(label, "highlight");
			gtk_box_append(GTK_BOX(box), label);
		}
		tooltip = g_strdup_printf("%s: %u room%s, collapsed. Click to expand", name, n, n == 1 ? "" : "s");
	}
	else
		tooltip = g_strdup_printf("%s. Click to collapse; right-click for more", name);
	gtk_button_set_child(GTK_BUTTON(button), box);
	gtk_widget_set_tooltip_text(button, tooltip);
	gtk_accessible_update_state(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_STATE_EXPANDED, !folded, -1);
	g_object_set_data_full(G_OBJECT(button), "lattice-group-id", g_strdup(id), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_group_row_clicked), self);
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), GDK_BUTTON_SECONDARY);
	g_signal_connect(click, "pressed", G_CALLBACK(on_header_click), self);
	gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(click));
	gtk_gesture_single_set_touch_only(GTK_GESTURE_SINGLE(press), TRUE);
	g_signal_connect(press, "pressed", G_CALLBACK(on_header_long_press), self);
	gtk_widget_add_controller(button, GTK_EVENT_CONTROLLER(press));
	add_room_drop(self, button, G_CALLBACK(on_group_drop));
	return button;
}

/*
 * fill_rows:
 *
 * The group rows that go in one place: the folded groups after @after
 * (a shown group, or NULL: from the start) up to @upto (the next shown
 * group, drawn last; NULL: to the end, for the footer).
 */
static void
fill_rows(
	LatticeGtkBackend *self,
	GtkWidget         *box,
	const gchar       *after,
	const gchar       *upto
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	g_autoptr(GListModel) present = NULL;
	GtkWidget *child;
	gboolean on = (after == NULL);
	guint i;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
	if (rooms == NULL)
		return;
	present = lattice_room_list_model_list_present_groups(rooms);
	for (i = 0; i < g_list_model_get_n_items(present); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(present, i);
		const gchar *id = lattice_room_group_get_id(group);

		if (!on)
		{
			on = g_strcmp0(id, after) == 0;
			continue;
		}
		if (g_strcmp0(id, upto) == 0)
			break;
		if (lattice_room_list_model_get_group_folded(rooms, id))
			gtk_box_append(GTK_BOX(box), group_row(self, id));
	}
	if (upto != NULL)
		gtk_box_append(GTK_BOX(box), group_row(self, upto));
}

/* A header: the folded groups since the shown group above, then its own. */
static void
header_fill(
	LatticeGtkBackend *self,
	GtkListHeader     *header
){
	GtkWidget *box = gtk_list_header_get_child(header);
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	LatticeRoomListItem *item = gtk_list_header_get_item(header);
	const gchar *id = NULL;
	const gchar *above = NULL;
	guint start = gtk_list_header_get_start(header);

	if (item != NULL && rooms != NULL)
		id = lattice_room_list_model_get_group_id(rooms, lattice_room_list_item_get_room_id(item));
	if (rooms != NULL && start > 0 && start != GTK_INVALID_LIST_POSITION)
	{
		g_autoptr(LatticeRoomListItem) prev = g_list_model_get_item(G_LIST_MODEL(rooms), start - 1);

		if (prev != NULL)
			above = lattice_room_list_model_get_group_id(rooms, lattice_room_list_item_get_room_id(prev));
	}
	if (id == NULL)
		return;
	fill_rows(self, box, above, id);
}

static void
on_header_setup(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	(void)factory;
	(void)user_data;
	gtk_widget_add_css_class(box, "lattice-room-group-rows");
	gtk_list_header_set_child(GTK_LIST_HEADER(object), box);
}

static void
on_header_bind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	LatticeGtkBackend *self = user_data;

	(void)factory;
	if (self->group_headers == NULL)
		self->group_headers = g_ptr_array_new();
	g_ptr_array_add(self->group_headers, object);
	header_fill(self, GTK_LIST_HEADER(object));
}

static void
on_header_unbind(
	GtkSignalListItemFactory *factory,
	GObject                  *object,
	gpointer                  user_data
){
	LatticeGtkBackend *self = user_data;

	(void)factory;
	if (self->group_headers != NULL)
		g_ptr_array_remove(self->group_headers, object);
}

/**
 * lattice_gtk_room_groups_refresh:
 * @self: the backend
 *
 * The groups changed (collapsed, expanded, reordered, a folded group's
 * counts): every bound header and the footer are filled again (a header
 * whose rows did not move is not rebound by the list view).
 */
void
lattice_gtk_room_groups_refresh(
	LatticeGtkBackend *self
){
	LatticeRoomListModel *rooms = lattice_app_get_rooms(self->app);
	guint n;
	guint i;

	for (i = 0; self->group_headers != NULL && i < self->group_headers->len; i++)
		header_fill(self, g_ptr_array_index(self->group_headers, i));
	if (self->group_footer == NULL)
		return;
	/* the footer: folded groups after the last shown room's group */
	n = (rooms != NULL) ? g_list_model_get_n_items(G_LIST_MODEL(rooms)) : 0;
	if (n > 0)
	{
		g_autoptr(LatticeRoomListItem) last = g_list_model_get_item(G_LIST_MODEL(rooms), n - 1);

		fill_rows(self, self->group_footer,
		          lattice_room_list_model_get_group_id(rooms, lattice_room_list_item_get_room_id(last)), NULL);
	}
	else
		fill_rows(self, self->group_footer, NULL, NULL);
	gtk_widget_set_visible(self->group_footer, gtk_widget_get_first_child(self->group_footer) != NULL);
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
	g_signal_connect(factory, "unbind", G_CALLBACK(on_header_unbind), self);
	return factory;
}
