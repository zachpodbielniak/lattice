/* lattice-gtk-room-addresses.c - a room's addresses in its settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two groups of the General page (lattice_gtk_room_addresses_add()):
 *
 *   Published addresses   the main one (of those there are), the switch for
 *                         the homeserver's public directory, the others with
 *                         a button to take each back, and an entry
 *   Local addresses       those of the user's own homeserver, with a button
 *                         to delete each, and an entry
 *
 * What is published comes from the room (LatticeRoom::changed fills the
 * groups again); the local ones and the switch are asked of the server when
 * the page opens and after each change.  The library checks every address,
 * and its answer, or the server's, is a toast.
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend *self;
	LatticeRoom       *room;        /* ref */
	GCancellable      *cancel;      /* the page's life */
	GtkWidget         *published;   /* AdwPreferencesGroup; it owns this */
	GtkWidget         *local;       /* AdwPreferencesGroup */
	GtkWidget         *main_row;    /* AdwComboRow */
	GtkWidget         *listed_row;  /* AdwSwitchRow */
	GtkWidget         *publish_row; /* AdwEntryRow */
	GtkWidget         *local_row;   /* AdwEntryRow */
	GPtrArray         *rows;        /* the rows of single addresses, both groups' */
	GStrv              addresses;   /* the server's, or NULL: not known */
	GStrv              choices;     /* of main_row; the first is "" for none */
	gboolean           listed;
	gboolean           filling;     /* our own changes of the rows */
	gboolean           gone;        /* the settings closed: no rows any more */
	gulong             changed_id;
} Addresses;

static void addresses_fill(Addresses *a);
static void addresses_load(Addresses *a);

/* The settings closed; an answer may still be on its way. */
static void
on_page_destroyed(
	GtkWidget *group,
	gpointer   user_data
){
	Addresses *a = user_data;

	(void)group;
	a->gone = TRUE;
	g_cancellable_cancel(a->cancel);
	g_clear_signal_handler(&a->changed_id, a->room);
}

static void
addresses_free(
	gpointer data
){
	Addresses *a = data;

	g_object_unref(a->cancel);
	g_clear_signal_handler(&a->changed_id, a->room);
	g_object_unref(a->room);
	g_ptr_array_unref(a->rows);
	g_strfreev(a->addresses);
	g_strfreev(a->choices);
	g_free(a);
}

/* A change was answered.  The page may be gone: its groups are held for
 * the length of the call. */
static void
on_address_changed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) group = user_data;
	Addresses *a = g_object_get_data(G_OBJECT(group), "lattice-addresses");
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_room_action_finish(LATTICE_ROOM(source), result, &error);

	if (!ok)
		lattice_gtk_toast(a->self, error->message);
	if (a->gone)
		return;
	/* what the server has now; after a refusal the rows go back to it */
	addresses_load(a);
	addresses_fill(a);
}

/* ── the server's answer ─────────────────────────────────────────────── */

static void
on_addresses_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) group = user_data;
	Addresses *a = g_object_get_data(G_OBJECT(group), "lattice-addresses");
	g_autoptr(GError) error = NULL;
	gboolean listed = FALSE;
	GStrv addresses = lattice_room_load_local_addresses_finish(LATTICE_ROOM(source), result, &listed, &error);

	if (addresses == NULL)
	{
		if (!a->gone && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(a->local), error->message);
		return;
	}
	if (a->gone)
	{
		g_strfreev(addresses);
		return;
	}
	g_strfreev(a->addresses);
	a->addresses = addresses;
	a->listed = listed;
	addresses_fill(a);
}

static void
addresses_load(
	Addresses *a
){
	lattice_room_load_local_addresses_async(a->room, a->cancel, on_addresses_loaded, g_object_ref(a->published));
}

/* ── what the user does ──────────────────────────────────────────────── */

/* Publishes @main_address and the others, without @drop and with @add. */
static void
publish(
	Addresses   *a,
	const gchar *main_address,
	const gchar *drop,
	const gchar *add
){
	g_auto(GStrv) others = lattice_room_get_other_addresses(a->room);
	g_autoptr(GPtrArray) next = g_ptr_array_new();
	guint i;

	for (i = 0; others[i] != NULL; i++)
		if (g_strcmp0(others[i], drop) != 0)
			g_ptr_array_add(next, others[i]);
	if (add != NULL)
		g_ptr_array_add(next, (gpointer)add);
	g_ptr_array_add(next, NULL);
	lattice_room_publish_addresses_async(a->room, main_address, (const gchar * const *)next->pdata, NULL,
	                                     on_address_changed, g_object_ref(a->published));
}

static void
on_main_selected(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	Addresses *a = user_data;
	guint at = adw_combo_row_get_selected(ADW_COMBO_ROW(row));

	(void)pspec;
	if (a->filling || a->choices == NULL || at >= g_strv_length(a->choices))
		return;
	publish(a, *a->choices[at] != '\0' ? a->choices[at] : NULL, NULL, NULL);
}

static void
on_listed_toggled(
	GObject    *row,
	GParamSpec *pspec,
	gpointer    user_data
){
	Addresses *a = user_data;

	(void)pspec;
	if (!a->filling)
		lattice_room_set_listed_async(a->room, adw_switch_row_get_active(ADW_SWITCH_ROW(row)), NULL, on_address_changed,
		                              g_object_ref(a->published));
}

/* The address typed in @row, which is emptied; NULL and a toast for none. */
static gchar *
take_address(
	Addresses   *a,
	AdwEntryRow *row
){
	g_autoptr(GError) error = NULL;
	gchar *address = lattice_room_normalize_address(a->room, gtk_editable_get_text(GTK_EDITABLE(row)), &error);

	if (address == NULL)
		lattice_gtk_toast(a->self, error->message);
	else
		gtk_editable_set_text(GTK_EDITABLE(row), "");
	return address;
}

static void
on_publish_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Addresses *a = user_data;
	g_autofree gchar *address = take_address(a, row);

	if (address != NULL)
		publish(a, lattice_room_get_canonical_alias(a->room), NULL, address);
}

static void
on_local_apply(
	AdwEntryRow *row,
	gpointer     user_data
){
	Addresses *a = user_data;
	g_autofree gchar *address = take_address(a, row);

	if (address != NULL)
		lattice_room_add_local_address_async(a->room, address, NULL, on_address_changed, g_object_ref(a->published));
}

static void
on_unpublish_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Addresses *a = user_data;

	publish(a, lattice_room_get_canonical_alias(a->room), g_object_get_data(G_OBJECT(button), "lattice-address"), NULL);
}

static void
on_delete_clicked(
	GtkButton *button,
	gpointer   user_data
){
	Addresses *a = user_data;

	lattice_room_remove_local_address_async(a->room, g_object_get_data(G_OBJECT(button), "lattice-address"), NULL,
	                                        on_address_changed, g_object_ref(a->published));
}

/* ── the rows ────────────────────────────────────────────────────────── */

/* One address with its button. */
static void
add_row(
	Addresses   *a,
	GtkWidget   *group,
	const gchar *address,
	const gchar *tooltip,
	GCallback    clicked,
	gboolean     may
){
	GtkWidget *row = adw_action_row_new();
	GtkWidget *button = gtk_button_new_from_icon_name("window-close-symbolic");

	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), address);
	adw_preferences_row_set_title_selectable(ADW_PREFERENCES_ROW(row), TRUE);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	gtk_widget_set_tooltip_text(button, tooltip);
	gtk_widget_set_sensitive(button, may);
	g_object_set_data_full(G_OBJECT(button), "lattice-address", g_strdup(address), g_free);
	g_signal_connect(button, "clicked", clicked, a);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	g_object_set_data(G_OBJECT(row), "lattice-group", group);
	g_ptr_array_add(a->rows, row);
}

/* Adds @address to the main address's choices once. */
static void
add_choice(
	GPtrArray   *choices,
	const gchar *address
){
	if (address != NULL && !g_ptr_array_find_with_equal_func(choices, address, g_str_equal, NULL))
		g_ptr_array_add(choices, g_strdup(address));
}

static void
addresses_fill(
	Addresses *a
){
	const gchar *current = lattice_room_get_canonical_alias(a->room);
	g_auto(GStrv) others = lattice_room_get_other_addresses(a->room);
	gboolean may = lattice_room_can(a->room, LATTICE_ROOM_PERMISSION_SET_ADDRESSES);
	GPtrArray *choices = g_ptr_array_new();
	g_autoptr(GtkStringList) names = gtk_string_list_new(NULL);
	guint selected = 0;
	guint i;

	a->filling = TRUE;
	for (i = 0; i < a->rows->len; i++)
	{
		GtkWidget *row = g_ptr_array_index(a->rows, i);

		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(g_object_get_data(G_OBJECT(row), "lattice-group")), row);
	}
	g_ptr_array_set_size(a->rows, 0);

	/* the main one: any address there is */
	g_ptr_array_add(choices, g_strdup(""));
	add_choice(choices, current);
	for (i = 0; others[i] != NULL; i++)
		add_choice(choices, others[i]);
	for (i = 0; a->addresses != NULL && a->addresses[i] != NULL; i++)
		add_choice(choices, a->addresses[i]);
	for (i = 0; i < choices->len; i++)
	{
		const gchar *one = g_ptr_array_index(choices, i);

		gtk_string_list_append(names, *one != '\0' ? one : "None");
		if (g_strcmp0(one, current) == 0)
			selected = i;
	}
	g_ptr_array_add(choices, NULL);
	g_strfreev(a->choices);
	a->choices = (GStrv)g_ptr_array_free(choices, FALSE);
	adw_combo_row_set_model(ADW_COMBO_ROW(a->main_row), G_LIST_MODEL(names));
	adw_combo_row_set_selected(ADW_COMBO_ROW(a->main_row), selected);
	gtk_widget_set_sensitive(a->main_row, may);
	gtk_widget_set_sensitive(a->publish_row, may);

	/* unknown until the server said it */
	adw_switch_row_set_active(ADW_SWITCH_ROW(a->listed_row), a->listed);
	gtk_widget_set_sensitive(a->listed_row, a->addresses != NULL && may);

	for (i = 0; others[i] != NULL; i++)
		add_row(a, a->published, others[i], "Stop publishing this address", G_CALLBACK(on_unpublish_clicked), may);
	for (i = 0; a->addresses != NULL && a->addresses[i] != NULL; i++)
		add_row(a, a->local, a->addresses[i], "Delete this address: links to it stop working",
		        G_CALLBACK(on_delete_clicked), TRUE);
	a->filling = FALSE;
}

static void
on_room_changed(
	LatticeRoom *room,
	gpointer     user_data
){
	(void)room;
	addresses_fill(user_data);
}

static GtkWidget *
entry_row(
	GtkWidget   *group,
	const gchar *title,
	GCallback    apply,
	gpointer     data
){
	GtkWidget *row = adw_entry_row_new();

	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), title);
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(row), TRUE);
	g_signal_connect(row, "apply", apply, data);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);
	return row;
}

/**
 * lattice_gtk_room_addresses_add:
 * @self: the backend
 * @room: a room or a space
 * @page: its General page
 *
 * Appends "Published addresses" and "Local addresses" to @page.
 */
void
lattice_gtk_room_addresses_add(
	LatticeGtkBackend  *self,
	LatticeRoom        *room,
	AdwPreferencesPage *page
){
	Addresses *a = g_new0(Addresses, 1);
	g_autofree gchar *server = lattice_room_get_address_server(room);
	g_autofree gchar *directory = NULL;
	g_autofree gchar *local = NULL;

	a->self = self;
	a->room = g_object_ref(room);
	a->cancel = g_cancellable_new();
	a->rows = g_ptr_array_new();

	a->published = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(a->published), "Published addresses");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(a->published),
	                                      "Anybody on any server can join with these, if they may join. An address has "
	                                      "to exist before it can be published: add it below first.");
	a->main_row = adw_combo_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(a->main_row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(a->main_row), "Main address");
	g_signal_connect(a->main_row, "notify::selected", G_CALLBACK(on_main_selected), a);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(a->published), a->main_row);
	directory = g_strdup_printf("In the public directory of %s, for everybody to find", server != NULL ? server : "your server");
	a->listed_row = adw_switch_row_new();
	adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(a->listed_row), FALSE);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(a->listed_row), "List this room");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(a->listed_row), directory);
	g_signal_connect(a->listed_row, "notify::active", G_CALLBACK(on_listed_toggled), a);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(a->published), a->listed_row);
	a->publish_row = entry_row(a->published, "Publish another address", G_CALLBACK(on_publish_apply), a);
	adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(a->published));

	a->local = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(a->local), "Local addresses");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(a->local),
	                                      "They lead to this room, and nobody is told of them until they are published.");
	local = g_strdup_printf("Add an address (my-room:%s)", server != NULL ? server : "server");
	a->local_row = entry_row(a->local, local, G_CALLBACK(on_local_apply), a);
	adw_preferences_page_add(page, ADW_PREFERENCES_GROUP(a->local));

	a->changed_id = g_signal_connect(room, "changed", G_CALLBACK(on_room_changed), a);
	g_object_set_data_full(G_OBJECT(a->published), "lattice-addresses", a, addresses_free);
	g_signal_connect(a->published, "destroy", G_CALLBACK(on_page_destroyed), a);
	addresses_fill(a);
	addresses_load(a);
}

/* ── make gui-smoke ──────────────────────────────────────────────────── */

#define ADDRESSES_SMOKE_ROOM    "!design:mock.test"
#define ADDRESSES_SMOKE_ADDRESS "#my-room:mock.test"
#define ADDRESSES_SMOKE_WAIT_US (6 * G_USEC_PER_SEC)

typedef struct
{
	LatticeGtkBackend *self;
	GSourceFunc        next;   /* the screenshot, which ends the run */
	gint64             until;
	guint              step;
} AddressesSmoke;

static Addresses *
addresses_find(
	GtkWidget *widget
){
	GtkWidget *child;
	Addresses *a = g_object_get_data(G_OBJECT(widget), "lattice-addresses");

	for (child = gtk_widget_get_first_child(widget); child != NULL && a == NULL; child = gtk_widget_get_next_sibling(child))
		a = addresses_find(child);
	return a;
}

/* The button of @address's row in @group. */
static GtkWidget *
addresses_button(
	Addresses   *a,
	GtkWidget   *group,
	GtkWidget   *widget,
	const gchar *address
){
	GtkWidget *found = NULL;
	GtkWidget *child;
	guint i;

	if (widget == NULL)
	{
		for (i = 0; i < a->rows->len && found == NULL; i++)
			if (g_object_get_data(G_OBJECT(g_ptr_array_index(a->rows, i)), "lattice-group") == group)
				found = addresses_button(a, group, g_ptr_array_index(a->rows, i), address);
		return found;
	}
	if (GTK_IS_BUTTON(widget))
		return g_strcmp0(g_object_get_data(G_OBJECT(widget), "lattice-address"), address) == 0 ? widget : NULL;
	for (child = gtk_widget_get_first_child(widget); child != NULL && found == NULL; child = gtk_widget_get_next_sibling(child))
		found = addresses_button(a, group, child, address);
	return found;
}

/* Whether the open chat tells of @text. */
static gboolean
addresses_told(
	LatticeGtkBackend *self,
	const gchar       *text
){
	GListModel *rows = G_LIST_MODEL(lattice_app_get_timeline(self->app, ADDRESSES_SMOKE_ROOM));
	guint i;

	for (i = 0; rows != NULL && i < g_list_model_get_n_items(rows); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(rows, i);
		const gchar *body = lattice_timeline_item_get_body(item);

		if (body != NULL && strstr(body, text) != NULL)
			return TRUE;
	}
	return FALSE;
}

/* Whether what step @step waits for is so. */
static gboolean
addresses_smoke_ready(
	Addresses *a,
	guint      step
){
	gboolean has = a->addresses != NULL && g_strv_contains((const gchar * const *)a->addresses, ADDRESSES_SMOKE_ADDRESS);

	switch (step)
	{
	case 0: return a->addresses != NULL;
	case 1: return has;
	case 2: return g_strcmp0(lattice_room_get_canonical_alias(a->room), ADDRESSES_SMOKE_ADDRESS) == 0;
	case 3: return a->listed;
	default: return !has;
	}
}

static gboolean
addresses_smoke_step(
	gpointer user_data
){
	AddressesSmoke *s = user_data;
	AdwDialog *dialog = adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(s->self->window));
	Addresses *a = dialog != NULL ? addresses_find(GTK_WIDGET(dialog)) : NULL;
	guint i;

	if ((a == NULL || !addresses_smoke_ready(a, s->step)) && g_get_monotonic_time() < s->until)
		return G_SOURCE_CONTINUE;
	s->until = g_get_monotonic_time() + ADDRESSES_SMOKE_WAIT_US;
	if (a == NULL)
	{
		g_print("gui-smoke: addresses: no settings\n");
		s->step = 4;
	}
	else
	{
		gboolean ok = addresses_smoke_ready(a, s->step);

		switch (s->step)
		{
		case 0:
			g_print("gui-smoke: addresses: at first %s\n", ok && a->addresses[0] == NULL ? "none" : "NOT none");
			gtk_editable_set_text(GTK_EDITABLE(a->local_row), "my-room");
			g_signal_emit_by_name(a->local_row, "apply");
			break;
		case 1:
			g_print("gui-smoke: addresses: local one added: %s\n", ok ? "yes" : "no");
			for (i = 0; a->choices[i] != NULL; i++)
				if (g_strcmp0(a->choices[i], ADDRESSES_SMOKE_ADDRESS) == 0)
					adw_combo_row_set_selected(ADW_COMBO_ROW(a->main_row), i);
			break;
		case 2:
			g_print("gui-smoke: addresses: main one published: %s, told in the chat: %s\n", ok ? "yes" : "no",
			        addresses_told(s->self, "set the main address to " ADDRESSES_SMOKE_ADDRESS) ? "yes" : "no");
			adw_switch_row_set_active(ADW_SWITCH_ROW(a->listed_row), TRUE);
			break;
		case 3:
			g_print("gui-smoke: addresses: listed: %s\n", ok ? "yes" : "no");
			if (g_getenv("LATTICE_GUI_SMOKE_ADDRESSES_KEEP") != NULL)
			{
				/* a picture of them */
				GtkWidget *scroller = gtk_widget_get_ancestor(a->published, GTK_TYPE_SCROLLED_WINDOW);
				graphene_rect_t box;

				if (scroller != NULL && gtk_widget_compute_bounds(a->published, scroller, &box))
				{
					GtkAdjustment *v = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroller));

					gtk_adjustment_set_value(v, gtk_adjustment_get_value(v) + box.origin.y - 12);
				}
				s->step = 4;
				break;
			}
			{
				GtkWidget *button = addresses_button(a, a->local, NULL, ADDRESSES_SMOKE_ADDRESS);

				if (button != NULL)
					g_signal_emit_by_name(button, "clicked");
			}
			break;
		default:
			g_print("gui-smoke: addresses: local one deleted: %s\n", ok ? "yes" : "no");
			break;
		}
	}
	if (s->step++ < 4)
		return G_SOURCE_CONTINUE;
	g_timeout_add(400, s->next, s->self);
	g_free(s);
	return G_SOURCE_REMOVE;
}

/*
 * lattice_gtk_room_addresses_smoke:
 *
 * make gui-smoke (LATTICE_GUI_SMOKE_ADDRESSES=1, signed in to the mock):
 * in the room's settings a local address is added, made the main one,
 * the room listed, and the address deleted again; the chat tells of it.
 */
void
lattice_gtk_room_addresses_smoke(
	LatticeGtkBackend *self,
	GSourceFunc        next
){
	AddressesSmoke *s = g_new0(AddressesSmoke, 1);

	s->self = self;
	s->next = next;
	s->until = g_get_monotonic_time() + ADDRESSES_SMOKE_WAIT_US;
	lattice_gtk_room_settings_show(self, ADDRESSES_SMOKE_ROOM);
	g_timeout_add(200, addresses_smoke_step, s);
}
