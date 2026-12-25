/* lattice-lrg-groups.c - what can be done with a row of the room list
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A right click on a room, or M-x room-menu for the open one: its group,
 * notifications, settings, leaving.  A right click on a group's header, or
 * M-x room-groups: where it is, its name, deleting it.  The library does it
 * all, on the server and in the account's data; every other client of the
 * account follows.
 */

#include "lattice-lrg-private.h"

#include <string.h>

typedef struct
{
	gchar *id;        /* the room, or the group */
	gchar *name;      /* a new group's */
} Menu;

static void
menu_free(
	gpointer data
){
	Menu *m = data;

	g_free(m->id);
	g_free(m->name);
	g_free(m);
}

static LatticeLrgForm *
open_menu(
	LatticeLrgBackend         *self,
	const LatticeLrgFormFuncs *funcs,
	const gchar               *title,
	const gchar               *id
){
	Menu *m = g_new0(Menu, 1);
	LatticeLrgForm *form;

	m->id = g_strdup(id);
	form = lattice_lrg_open_form(self, funcs, title, m, menu_free);
	if (form != NULL)
		form->small = TRUE;
	return form;
}

/* ── a room ───────────────────────────────────────────────────────────── */

static void
room_menu_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	Menu *m = form->data;
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, m->id);
	const gchar *current = lattice_room_list_model_get_group_id(self->rooms, m->id);
	LatticeNotificationSettings *notifications = lattice_app_get_notification_settings(self->app);
	LatticeLrgFormRow *row;
	guint i;

	if (item == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "This room is not in the list any more.", NULL);
		return;
	}
	if ((lattice_room_list_item_get_flags(item) & LATTICE_ROOM_FLAGS_INVITE) != 0)
	{
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "open", "Look at the invitation", NULL, NULL);
		return;
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "open", "Open", NULL, NULL);
	if (form->self->pane->room_id != NULL && lattice_lrg_pane_showing(self, m->id, NULL) == NULL)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "beside", "Open beside this one", "In a pane of its own.", NULL);
	if (lattice_room_list_item_get_unread_count(item) > 0)
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "read", "Mark as read", NULL, NULL);
	if (current != NULL)
	{
		g_autoptr(GListModel) groups = lattice_room_list_model_list_groups(self->rooms);
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) names = g_strv_builder_new();
		gboolean plain = strcmp(current, LATTICE_ROOM_GROUP_PEOPLE) == 0 || strcmp(current, LATTICE_ROOM_GROUP_ROOMS) == 0;

		/* People and Rooms are where a room in no group is */
		g_strv_builder_add(ids, "");
		g_strv_builder_add(names, "No group");
		for (i = 0; i < g_list_model_get_n_items(groups); i++)
		{
			g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);
			LatticeRoomGroupKind kind = lattice_room_group_get_kind(group);

			if (kind == LATTICE_ROOM_GROUP_KIND_FAVOURITES || kind == LATTICE_ROOM_GROUP_KIND_LOW_PRIORITY ||
			    kind == LATTICE_ROOM_GROUP_KIND_CUSTOM)
			{
				g_strv_builder_add(ids, lattice_room_group_get_id(group));
				g_strv_builder_add(names, lattice_room_group_get_name(group));
			}
		}
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, NULL, "group", "Group", NULL, plain ? "" : current);
		row->picks = TRUE;
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(names);
		(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "new-group", "Move it to a new group",
		                           "A group of your own, on every device of this account.", NULL);
	}
	if (notifications != NULL)
	{
		g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
		g_autoptr(GStrvBuilder) labels = g_strv_builder_new();
		g_autofree gchar *now = g_strdup_printf("%d", (gint)lattice_notification_settings_get_room_level(notifications, m->id));

		for (i = 0; i <= LATTICE_ROOM_NOTIFICATION_MUTE; i++)
		{
			g_autofree gchar *id = g_strdup_printf("%u", i);

			g_strv_builder_add(ids, id);
			g_strv_builder_add(labels, lattice_room_notification_level_get_label((LatticeRoomNotificationLevel)i));
		}
		row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_CHOICE, NULL, "notify", "Notify me about", NULL, now);
		row->choices = g_strv_builder_end(ids);
		row->labels = g_strv_builder_end(labels);
	}
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "info", "About, people, settings", NULL, NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "export", "Export its messages", NULL, NULL);
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "leave", "Leave this room", NULL, "Leave\xe2\x80\xa6");
	row->danger = TRUE;
}

static void
on_level(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	lattice_lrg_form_say(form, lattice_notification_settings_finish(LATTICE_NOTIFICATION_SETTINGS(source), result, &error)
	                     ? "Done" : error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
room_menu_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeApp *app = form->self->app;
	LatticeNotificationSettings *notifications = lattice_app_get_notification_settings(app);
	Menu *m = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "group") == 0)
		(void)lattice_app_set_room_group(app, m->id, *value != '\0' ? value : NULL, &error);
	else if (strcmp(id, "new-group") == 0 && *value != '\0')
	{
		g_autofree gchar *group = lattice_app_add_room_group(app, value, &error);

		if (group != NULL)
			(void)lattice_app_set_room_group(app, m->id, group, &error);
	}
	else if (strcmp(id, "notify") == 0 && notifications != NULL)
		lattice_notification_settings_set_room_level_async(notifications, m->id,
		                                                   (LatticeRoomNotificationLevel)CLAMP(atoi(value), 0,
		                                                   LATTICE_ROOM_NOTIFICATION_MUTE), NULL, on_level, lattice_lrg_form_ref(form));
	if (error != NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static void
on_left(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_room_action_finish(LATTICE_ROOM(source), result, &error))
		lattice_lrg_form_say(form, error->message);
	else if (!form->closed)
		lattice_lrg_close_form(form);
	lattice_lrg_form_unref(form);
}

static void
on_leave(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;
	LatticeRoom *room = lattice_app_get_room(self->app, ((Menu *)form->data)->id);

	if (yes && room != NULL)
		lattice_room_leave_async(room, NULL, on_left, lattice_lrg_form_ref(form));
	lattice_lrg_form_unref(form);
}

static void
room_menu_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	Menu *m = form->data;
	/* the menu goes away with most of these, and its room's id with it */
	g_autofree gchar *room = g_strdup(m->id);

	if (strcmp(id, "leave") == 0)
	{
		lattice_lrg_ask_full(form, "Leave this room?", "You will need an invitation to come back to a private room.", "Leave", on_leave,
		                     lattice_lrg_form_ref(form), (GDestroyNotify)lattice_lrg_form_unref);
		return;
	}
	lattice_lrg_close_forms(self);
	if (strcmp(id, "read") == 0)
		lattice_app_mark_read(self->app, room);
	else if (strcmp(id, "open") == 0)
		lattice_lrg_open_room(self, room);
	else if (strcmp(id, "beside") == 0)
		lattice_lrg_open_beside(self, room, NULL);
	else if (strcmp(id, "info") == 0)
		lattice_lrg_open_room_page(self, room, "about");
	else if (strcmp(id, "export") == 0)
		lattice_lrg_open_export(self, room, NULL);
}

static const LatticeLrgFormFuncs room_menu_funcs = {
	.name = "room-menu", .fill = room_menu_fill, .set = room_menu_set, .act = room_menu_act
};

void
lattice_lrg_open_room_menu(
	LatticeLrgBackend *self,
	const gchar       *room_id
){
	LatticeRoomListItem *item = lattice_room_list_model_lookup(self->rooms, room_id);

	if (item != NULL)
		(void)open_menu(self, &room_menu_funcs, lattice_room_list_item_get_name(item), room_id);
}

/* ── a space ──────────────────────────────────────────────────────────── */

static void
space_menu_fill(
	LatticeLrgForm *form
){
	Menu *m = form->data;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "read", "Mark all as read",
	                           *m->id != '\0' ? "Every room in it." : "Every room.", NULL);
	if (*m->id == '\0')
		return;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "explore", "What is in it", "Rooms to join, or to add.", NULL);
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "info", "About, people, settings", NULL, NULL);
}

static void
space_menu_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	g_autofree gchar *space = g_strdup(((Menu *)form->data)->id);
	g_autofree gchar *what = g_strdup(id);

	lattice_lrg_close_form(form);
	if (strcmp(what, "read") == 0)
	{
		guint n = lattice_app_mark_all_read(self->app, *space != '\0' ? space : NULL);
		g_autofree gchar *text = n == 0 ? g_strdup("Nothing was unread")
		                         : g_strdup_printf("Marked %u %s as read", n, n == 1 ? "room" : "rooms");

		lattice_lrg_set_status(self, text);
	}
	else if (strcmp(what, "explore") == 0)
		lattice_lrg_open_space(self, space);
	else
		lattice_lrg_open_room_page(self, space, "about");
}

static const LatticeLrgFormFuncs space_menu_funcs = { .name = "space-menu", .fill = space_menu_fill, .act = space_menu_act };

/* @space_id is empty for all rooms. */
void
lattice_lrg_open_space_menu(
	LatticeLrgBackend *self,
	const gchar       *space_id
){
	LatticeRoomListItem *space = *space_id != '\0' ? lattice_room_list_model_lookup(self->rooms, space_id) : NULL;

	(void)open_menu(self, &space_menu_funcs, space != NULL ? lattice_room_list_item_get_name(space) : *space_id != '\0' ? "Space"
	                : "All rooms", space_id);
}

/* ── a group ──────────────────────────────────────────────────────────── */

static void
group_fill(
	LatticeLrgForm *form
){
	Menu *m = form->data;
	g_autofree gchar *name = lattice_room_group_name_for_id(m->id);
	LatticeLrgFormRow *row;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "up", "Higher in the list", NULL, "Move up");
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "down", "Lower in the list", NULL, "Move down");
	if (lattice_room_group_kind_for_id(m->id) != LATTICE_ROOM_GROUP_KIND_CUSTOM)
		return;
	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "name", "Name", "Its rooms stay in it.", name);
	row = lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, "delete", "Delete this group",
	                           "Its rooms go back to People or Rooms; no room is left.", "Delete\xe2\x80\xa6");
	row->danger = TRUE;
}

static void
group_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Menu *m = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "name") == 0)
	{
		/* a renamed group has another id */
		gchar *renamed = lattice_app_rename_room_group(form->self->app, m->id, value, &error);

		if (renamed == NULL)
			lattice_lrg_form_say(form, error != NULL ? error->message : "That did not work");
		else
		{
			g_free(m->id);
			m->id = renamed;
		}
	}
	lattice_lrg_form_update(form);
}

static void
on_delete(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (yes && !lattice_app_remove_room_group(self->app, ((Menu *)form->data)->id, &error))
		lattice_lrg_form_say(form, error->message);
	else if (yes && !form->closed)
		lattice_lrg_close_form(form);
	lattice_lrg_form_unref(form);
}

static void
group_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Menu *m = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "delete") == 0)
	{
		g_autofree gchar *name = lattice_room_group_name_for_id(m->id);

		lattice_lrg_ask_full(form, "Delete this group?", name, "Delete", on_delete, lattice_lrg_form_ref(form),
		                     (GDestroyNotify)lattice_lrg_form_unref);
		return;
	}
	if (!lattice_app_move_room_group(form->self->app, m->id, strcmp(id, "up") == 0 ? -1 : 1, &error))
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static const LatticeLrgFormFuncs group_funcs = {
	.name = "group", .fill = group_fill, .set = group_set, .act = group_act
};

void
lattice_lrg_open_group_menu(
	LatticeLrgBackend *self,
	const gchar       *group_id
){
	g_autofree gchar *name = lattice_room_group_name_for_id(group_id);

	(void)open_menu(self, &group_funcs, name, group_id);
}

/* ── all of them ──────────────────────────────────────────────────────── */

static void
groups_fill(
	LatticeLrgForm *form
){
	g_autoptr(GListModel) groups = lattice_room_list_model_list_groups(form->self->rooms);
	guint i;

	(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "new-group", "A new group",
	                           "In the room list, on every device of this account.", NULL);
	for (i = 0; i < g_list_model_get_n_items(groups); i++)
	{
		g_autoptr(LatticeRoomGroup) group = g_list_model_get_item(groups, i);
		g_autofree gchar *id = g_strconcat("group:", lattice_room_group_get_id(group), NULL);

		if (lattice_room_group_get_kind(group) != LATTICE_ROOM_GROUP_KIND_INVITES)
			(void)lattice_lrg_form_row(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, lattice_room_group_get_name(group), NULL,
			                           lattice_room_group_get_kind(group) == LATTICE_ROOM_GROUP_KIND_CUSTOM ? "yours" : NULL);
	}
}

static void
groups_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	g_autoptr(GError) error = NULL;
	g_autofree gchar *made = NULL;

	if (strcmp(id, "new-group") == 0 && *value != '\0' &&
	    (made = lattice_app_add_room_group(form->self->app, value, &error)) == NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static void
groups_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	if (g_str_has_prefix(id, "group:"))
		lattice_lrg_open_group_menu(form->self, id + 6);
}

static const LatticeLrgFormFuncs groups_funcs = {
	.name = "groups", .fill = groups_fill, .set = groups_set, .act = groups_act
};

void
lattice_lrg_open_groups(
	LatticeLrgBackend *self
){
	(void)open_menu(self, &groups_funcs, "Groups of rooms", "");
}
