/* lattice-gtk-people.c - people to choose from under a field that names one
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * "Invite" and its like take Matrix ids.  lattice_gtk_people_new() makes
 * the list that opens under such a field while it has the keyboard: the
 * people the user knows (lattice_app_get_people()) who match what is typed
 * (lattice_people_match()).  A click, Return or Tab writes the id
 * (lattice_people_apply()); Up and Down move, Escape closes the list and
 * leaves the dialog open.  An id can still be typed in full: Return is the
 * dialog's when nothing is highlighted.
 *
 * It is a revealer in the dialog's own layout, as the composer's list is,
 * and not a popover: it never takes the focus from the field, it scrolls
 * with the dialog on a phone, and it does not lie over the buttons.
 */

#include "lattice-gtk-private.h"

#define PEOPLE_AVATAR_PX (28)
#define PEOPLE_LIST_PX   (232)

typedef struct
{
	LatticeGtkBackend *self;
	GtkWidget         *field;     /* the GtkEditable; it owns this */
	GtkWidget         *revealer;
	GtkListBox        *list;
	GListModel        *people;    /* ref */
	GListModel        *present;   /* ref: the room's members, or NULL */
	GListModel        *matches;   /* ref: what the list shows */
	gulong             people_id;
	gint               active;    /* the highlighted row, or -1 */
	gboolean           many;
	gboolean           focused;
	gboolean           applying;  /* our own change of the text */
} People;

static void
people_free(
	gpointer data
){
	People *p = data;

	g_signal_handler_disconnect(p->people, p->people_id);
	g_object_unref(p->people);
	g_clear_object(&p->present);
	g_clear_object(&p->matches);
	g_object_unref(p->revealer);
	g_free(p);
}

static void
people_hide(
	People *p
){
	gtk_revealer_set_reveal_child(GTK_REVEALER(p->revealer), FALSE);
	gtk_widget_set_visible(p->revealer, FALSE);
	p->active = -1;
}

static gboolean
people_shown(
	People *p
){
	return gtk_widget_get_visible(p->revealer) && p->matches != NULL && g_list_model_get_n_items(p->matches) > 0;
}

/* Highlights row @index and scrolls it into sight; -1 for none.  The rows
 * never have the focus, so the list does not scroll by itself. */
static void
people_set_active(
	People *p,
	gint    index
){
	GtkListBoxRow *row = p->active >= 0 ? gtk_list_box_get_row_at_index(p->list, p->active) : NULL;
	GtkWidget *scroller = gtk_widget_get_ancestor(GTK_WIDGET(p->list), GTK_TYPE_SCROLLED_WINDOW);
	graphene_rect_t box;

	if (row != NULL)
		gtk_widget_remove_css_class(GTK_WIDGET(row), "lattice-completion-active");
	p->active = index;
	row = index >= 0 ? gtk_list_box_get_row_at_index(p->list, index) : NULL;
	if (row == NULL)
		return;
	gtk_widget_add_css_class(GTK_WIDGET(row), "lattice-completion-active");
	if (scroller != NULL && gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(p->list), &box))
		gtk_adjustment_clamp_page(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller)), box.origin.y,
		                          box.origin.y + box.size.height);
}

/* One person: picture, name, id.  Names are a stranger's text: labels
 * without markup, cut to the width there is. */
static GtkWidget *
people_row(
	People        *p,
	LatticeMember *member
){
	const gchar *user_id = lattice_member_get_user_id(member);
	const gchar *name = lattice_member_get_display_name(member);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *avatar;
	GtkWidget *label;

	if (name == NULL || *name == '\0')
		name = user_id;
	/* the initial of a bare id is its first letter, not the '@' */
	avatar = adw_avatar_new(PEOPLE_AVATAR_PX, *name == '@' ? name + 1 : name, TRUE);
	lattice_gtk_media_load_avatar(p->self, avatar, lattice_member_get_avatar_mxc(member));
	gtk_box_append(GTK_BOX(box), avatar);
	label = gtk_label_new(name);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
	gtk_box_append(GTK_BOX(text), label);
	if (g_strcmp0(name, user_id) != 0)
	{
		/* two people can have one name: the id tells them apart */
		label = gtk_label_new(user_id);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_widget_add_css_class(label, "lattice-completion-detail");
		gtk_box_append(GTK_BOX(text), label);
	}
	gtk_widget_set_valign(text, GTK_ALIGN_CENTER);
	gtk_widget_set_hexpand(text, TRUE);
	gtk_box_append(GTK_BOX(box), text);
	return box;
}

/* Asks the library who matches at the cursor and shows them. */
static void
people_update(
	People *p
){
	const gchar *text = gtk_editable_get_text(GTK_EDITABLE(p->field));
	gint cursor = gtk_editable_get_position(GTK_EDITABLE(p->field));
	guint n;
	guint i;

	if (p->applying)
		return;
	g_clear_object(&p->matches);
	p->active = -1;
	gtk_list_box_remove_all(p->list);
	if (!p->focused || !gtk_widget_is_sensitive(p->field))
	{
		people_hide(p);
		return;
	}
	p->matches = lattice_people_match(p->people, text, cursor, p->present, 0);
	n = g_list_model_get_n_items(p->matches);
	if (n == 0)
	{
		people_hide(p);
		return;
	}
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(p->matches, i);

		gtk_list_box_append(p->list, people_row(p, member));
	}
	gtk_widget_set_visible(p->revealer, TRUE);
	gtk_revealer_set_reveal_child(GTK_REVEALER(p->revealer), TRUE);
	/* Return is the dialog's in an empty field and after a whole id */
	people_set_active(p, lattice_people_is_complete(text, cursor) ? -1 : 0);
}

static void
people_accept(
	People *p,
	gint    index
){
	g_autoptr(LatticeMember) member = NULL;
	g_autofree gchar *text = NULL;
	gint cursor = 0;

	if (p->matches == NULL || index < 0)
		return;
	member = g_list_model_get_item(p->matches, (guint)index);
	if (member == NULL)
		return;
	text = lattice_people_apply(gtk_editable_get_text(GTK_EDITABLE(p->field)),
	                            gtk_editable_get_position(GTK_EDITABLE(p->field)), lattice_member_get_user_id(member),
	                            p->many, &cursor);
	p->applying = TRUE;
	gtk_editable_set_text(GTK_EDITABLE(p->field), text);
	gtk_editable_set_position(GTK_EDITABLE(p->field), cursor);
	p->applying = FALSE;
	people_hide(p);
}

static void
on_people_activated(
	GtkListBox    *list,
	GtkListBoxRow *row,
	gpointer       user_data
){
	(void)list;
	people_accept(user_data, gtk_list_box_row_get_index(row));
}

static void
on_field_changed(
	GtkEditable *field,
	gpointer     user_data
){
	(void)field;
	people_update(user_data);
}

/* The people were read (again) while the field is open. */
static void
on_people_changed(
	GListModel *people,
	guint       position,
	guint       removed,
	guint       added,
	gpointer    user_data
){
	(void)people;
	(void)position;
	(void)removed;
	(void)added;
	people_update(user_data);
}

static void
on_field_enter(
	GtkEventControllerFocus *focus,
	gpointer                 user_data
){
	People *p = user_data;

	(void)focus;
	p->focused = TRUE;
	/* reads them again when they are old */
	(void)lattice_app_get_people(p->self->app);
	people_update(p);
}

static void
on_field_leave(
	GtkEventControllerFocus *focus,
	gpointer                 user_data
){
	People *p = user_data;

	(void)focus;
	p->focused = FALSE;
	people_hide(p);
}

/* The keys of the list, before the field and the dialog see them. */
static gboolean
on_field_key(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	People *p = user_data;
	gint n;

	(void)controller;
	(void)keycode;
	if (!people_shown(p) || (state & (GDK_SHIFT_MASK | GDK_CONTROL_MASK | GDK_ALT_MASK)) != 0)
		return FALSE;
	n = (gint)g_list_model_get_n_items(p->matches);
	switch (keyval)
	{
	case GDK_KEY_Up:
		people_set_active(p, p->active <= 0 ? n - 1 : p->active - 1);
		return TRUE;
	case GDK_KEY_Down:
		people_set_active(p, (p->active + 1) % n);
		return TRUE;
	case GDK_KEY_Tab:
	case GDK_KEY_Return:
	case GDK_KEY_KP_Enter:
		if (p->active < 0)
			return FALSE;
		people_accept(p, p->active);
		return TRUE;
	case GDK_KEY_Escape:
		people_hide(p);
		return TRUE;
	default:
		return FALSE;
	}
}

/**
 * lattice_gtk_people_new:
 * @self: the backend
 * @field: a #GtkEditable that takes a Matrix id
 * @present: (nullable): a #GListModel of #LatticeMember: who is in the
 *   room already and is not offered
 * @many: whether @field takes several ids, with commas between
 *
 * The list of people for @field.  The caller puts it right below; it is
 * there only while it has somebody to offer.
 *
 * Returns: (transfer floating): the list's widget
 */
GtkWidget *
lattice_gtk_people_new(
	LatticeGtkBackend *self,
	GtkWidget         *field,
	GListModel        *present,
	gboolean           many
){
	People *p = g_new0(People, 1);
	GtkEventController *controller;
	GtkWidget *scroller;

	p->self = self;
	p->field = field;
	p->many = many;
	p->active = -1;
	p->people = g_object_ref(lattice_app_get_people(self->app));
	p->present = present != NULL ? g_object_ref(present) : NULL;

	p->list = GTK_LIST_BOX(gtk_list_box_new());
	gtk_list_box_set_selection_mode(p->list, GTK_SELECTION_NONE);
	gtk_list_box_set_activate_on_single_click(p->list, TRUE);
	/* a click must not take the keyboard from the field */
	gtk_widget_set_can_focus(GTK_WIDGET(p->list), FALSE);
	gtk_widget_add_css_class(GTK_WIDGET(p->list), "lattice-completion");
	gtk_accessible_update_property(GTK_ACCESSIBLE(p->list), GTK_ACCESSIBLE_PROPERTY_LABEL, "People you know", -1);
	g_signal_connect(p->list, "row-activated", G_CALLBACK(on_people_activated), p);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scroller), PEOPLE_LIST_PX);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), GTK_WIDGET(p->list));
	gtk_widget_set_margin_top(scroller, 6);
	p->revealer = g_object_ref_sink(gtk_revealer_new());
	gtk_revealer_set_transition_type(GTK_REVEALER(p->revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_DOWN);
	gtk_revealer_set_child(GTK_REVEALER(p->revealer), scroller);
	gtk_widget_set_visible(p->revealer, FALSE);

	p->people_id = g_signal_connect(p->people, "items-changed", G_CALLBACK(on_people_changed), p);
	g_signal_connect(field, "changed", G_CALLBACK(on_field_changed), p);
	controller = gtk_event_controller_focus_new();
	g_signal_connect(controller, "enter", G_CALLBACK(on_field_enter), p);
	g_signal_connect(controller, "leave", G_CALLBACK(on_field_leave), p);
	gtk_widget_add_controller(field, controller);
	controller = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(controller, GTK_PHASE_CAPTURE);
	g_signal_connect(controller, "key-pressed", G_CALLBACK(on_field_key), p);
	gtk_widget_add_controller(field, controller);
	g_object_set_data_full(G_OBJECT(field), "lattice-people", p, people_free);
	return p->revealer;
}

/* The first field with a list under @widget, or NULL. */
static People *
people_find(
	GtkWidget *widget
){
	GtkWidget *child;
	People *p = g_object_get_data(G_OBJECT(widget), "lattice-people");

	for (child = gtk_widget_get_first_child(widget); child != NULL && p == NULL; child = gtk_widget_get_next_sibling(child))
		p = people_find(child);
	return p;
}

typedef struct
{
	LatticeGtkBackend *self;
	GSourceFunc        next;   /* the screenshot, which ends the run */
} PeopleSmoke;

/* What the real keys made of it (tests/gi/real-keys.py). */
static gboolean
people_smoke_kept(
	gpointer user_data
){
	g_autofree PeopleSmoke *smoke = user_data;
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(smoke->self->window));
	People *p = dialog != NULL ? people_find(GTK_WIDGET(dialog)) : NULL;

	if (p == NULL)
		g_print("gui-smoke: people: after the keys: dialog closed\n");
	else
		g_print("gui-smoke: people: after the keys: field \"%s\", list %s\n", gtk_editable_get_text(GTK_EDITABLE(p->field)),
		        people_shown(p) ? "shown" : "hidden");
	/* the run ends with its report, however slow the machine is */
	g_idle_add(smoke->next, smoke->self);
	return G_SOURCE_REMOVE;
}

/*
 * people_smoke:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_PEOPLE=<text>, headless): types <text>
 * into the open dialog's field and prints whom the list offers, whether it
 * lies under the field, and what the field holds once the first was taken.
 * With LATTICE_GUI_SMOKE_PEOPLE_KEEP=<ms> the list stays, for a picture or
 * for real keys, and the field is printed that much later.
 */
static void
people_smoke(
	LatticeGtkBackend *self,
	const gchar       *text
){
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(self->window));
	People *p = dialog != NULL ? people_find(GTK_WIDGET(dialog)) : NULL;
	g_autoptr(GString) offered = g_string_new(NULL);
	guint i;

	if (p == NULL)
	{
		g_print("gui-smoke: people: no field\n");
		return;
	}
	gtk_widget_grab_focus(p->field);
	gtk_editable_set_text(GTK_EDITABLE(p->field), text);
	gtk_editable_set_position(GTK_EDITABLE(p->field), -1);
	people_update(p);
	for (i = 0; p->matches != NULL && i < g_list_model_get_n_items(p->matches); i++)
	{
		g_autoptr(LatticeMember) member = g_list_model_get_item(p->matches, i);

		g_string_append_printf(offered, " %s", lattice_member_get_user_id(member));
	}
	g_print("gui-smoke: people: \"%s\" offers%s\n", text, offered->len > 0 ? offered->str : " nobody");
	g_print("gui-smoke: people: list %s, field %s the keyboard\n", people_shown(p) ? "shown" : "hidden",
	        p->focused ? "has" : "lacks");
	if (g_getenv("LATTICE_GUI_SMOKE_PEOPLE_KEEP") != NULL)
		return;
	(void)on_field_key(NULL, GDK_KEY_Return, 0, 0, p);
	g_print("gui-smoke: people: field \"%s\", list %s\n", gtk_editable_get_text(GTK_EDITABLE(p->field)),
	        people_shown(p) ? "shown" : "hidden");
}

static gboolean
people_smoke_typed(
	gpointer user_data
){
	PeopleSmoke *smoke = user_data;
	const gchar *keep = g_getenv("LATTICE_GUI_SMOKE_PEOPLE_KEEP");

	people_smoke(smoke->self, g_getenv("LATTICE_GUI_SMOKE_PEOPLE"));
	if (keep != NULL)
	{
		g_timeout_add((guint)CLAMP(g_ascii_strtoull(keep, NULL, 10), 1, 60000), people_smoke_kept, smoke);
		return G_SOURCE_REMOVE;
	}
	/* the dialog settles around the list */
	g_timeout_add(600, smoke->next, smoke->self);
	g_free(smoke);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_people_smoke_start:
 * @next: the screenshot, once the dialog was checked
 *
 * Opens the dialog LATTICE_GUI_SMOKE_PEOPLE_IN names ("new-room", else the
 * open room's "Invite") and, once it is up, people_smoke().
 */
void
lattice_gtk_people_smoke_start(
	LatticeGtkBackend *self,
	GSourceFunc        next
){
	PeopleSmoke *smoke = g_new0(PeopleSmoke, 1);

	smoke->self = self;
	smoke->next = next;
	if (g_strcmp0(g_getenv("LATTICE_GUI_SMOKE_PEOPLE_IN"), "new-room") == 0)
		lattice_gtk_create_room_show(self);
	else
		lattice_gtk_room_info_activate(self, LATTICE_ROOM_SIDEBAR_ENTRY_INVITE);
	g_timeout_add(900, people_smoke_typed, smoke);
}
