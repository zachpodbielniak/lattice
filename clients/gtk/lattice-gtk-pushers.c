/* lattice-gtk-pushers.c - push gateways in Account settings
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation only: the account's pushers (LatticePusher, listed by the
 * library from GET /pushers) with Remove, and a form to add one: the
 * gateway URL (an HTTP push gateway or a UnifiedPush distributor's
 * /_matrix/push/v1/notify) and the push key.  The library validates with
 * matrix-glib's rules before anything is sent
 * (lattice_pusher_check()).
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeAccount    *account;    /* ref */
	GtkWidget         *group;      /* the listed pushers, weak */
	GPtrArray         *rows;       /* their rows */
	GtkWidget         *url;
	GtkWidget         *key;
	GtkWidget         *device;
} PushersView;

static void
view_clear(
	gpointer data
){
	PushersView *view = data;

	g_ptr_array_unref(view->rows);
	g_clear_object(&view->account);
}

static void
view_release(
	gpointer data
){
	g_rc_box_release_full(data, view_clear);
}

static void reload(PushersView *view);

static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PushersView *view = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_account_pusher_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_gtk_toast(view->backend, error->message);
	else if (view->group != NULL)
		reload(view);
	view_release(view);
}

static void
on_remove(
	GtkButton *button,
	gpointer   user_data
){
	PushersView *view = user_data;

	lattice_account_remove_pusher_async(view->account, g_object_get_data(G_OBJECT(button), "lattice-app-id"),
	                                    g_object_get_data(G_OBJECT(button), "lattice-pushkey"), NULL, on_done,
	                                    g_rc_box_acquire(view));
}

static void
on_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	PushersView *view = user_data;
	g_autoptr(GListModel) pushers = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	pushers = lattice_account_get_pushers_finish(LATTICE_ACCOUNT(source), result, &error);
	if (view->group == NULL)
	{
		view_release(view);
		return;
	}
	for (i = 0; i < view->rows->len; i++)
		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(view->group), view->rows->pdata[i]);
	g_ptr_array_set_size(view->rows, 0);
	if (pushers == NULL || g_list_model_get_n_items(pushers) == 0)
	{
		GtkWidget *row = adw_action_row_new();

		/* the subtitle is the homeserver's error text: never markup */
		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), pushers == NULL ? "Could not list the pushers"
		                                                                       : "No push gateways");
		if (error != NULL)
			adw_action_row_set_subtitle(ADW_ACTION_ROW(row), error->message);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(view->group), row);
		g_ptr_array_add(view->rows, row);
	}
	for (i = 0; pushers != NULL && i < g_list_model_get_n_items(pushers); i++)
	{
		g_autoptr(LatticePusher) pusher = g_list_model_get_item(pushers, i);
		g_autofree gchar *line = lattice_pusher_describe(pusher);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *button = gtk_button_new_with_label("Remove");

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_pusher_get_app_display_name(pusher) != NULL
		                                                       ? lattice_pusher_get_app_display_name(pusher)
		                                                       : lattice_pusher_get_app_id(pusher));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), line);
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		g_object_set_data_full(G_OBJECT(button), "lattice-app-id", g_strdup(lattice_pusher_get_app_id(pusher)),
		                       g_free);
		g_object_set_data_full(G_OBJECT(button), "lattice-pushkey", g_strdup(lattice_pusher_get_pushkey(pusher)),
		                       g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_remove), view);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(view->group), row);
		g_ptr_array_add(view->rows, row);
	}
	view_release(view);
}

static void
reload(
	PushersView *view
){
	lattice_account_get_pushers_async(view->account, NULL, on_listed, g_rc_box_acquire(view));
}

static void
on_add(
	GtkButton *button,
	gpointer   user_data
){
	PushersView *view = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *url = gtk_editable_get_text(GTK_EDITABLE(view->url));
	const gchar *key = gtk_editable_get_text(GTK_EDITABLE(view->key));

	/* the library says what is wrong before anything is sent */
	if (!lattice_pusher_check(url, key, NULL, &error))
	{
		lattice_gtk_toast(view->backend, error->message);
		return;
	}
	lattice_account_add_pusher_async(view->account, url, key, NULL,
	                                 gtk_editable_get_text(GTK_EDITABLE(view->device)), NULL, on_done,
	                                 g_rc_box_acquire(view));
	gtk_editable_set_text(GTK_EDITABLE(view->key), "");
}

/*
 * lattice_gtk_pushers_add_groups:
 *
 * "Push gateways" (the list) and the form to add one, on @page.
 */
void
lattice_gtk_pushers_add_groups(
	LatticeGtkBackend *self,
	LatticeAccount    *account,
	GtkWidget         *page
){
	PushersView *view;
	GtkWidget *form;
	GtkWidget *row;
	GtkWidget *button;

	view = g_rc_box_new0(PushersView);
	view->backend = self;
	view->account = g_object_ref(account);
	view->rows = g_ptr_array_new();
	view->group = adw_preferences_group_new();
	g_object_add_weak_pointer(G_OBJECT(view->group), (gpointer *)&view->group);
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(view->group), "Push gateways");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(view->group),
	                                      "Where your homeserver forwards notifications (every session's). A "
	                                      "desktop session needs none; add a UnifiedPush distributor or your own "
	                                      "gateway to be notified elsewhere.");
	g_object_set_data_full(G_OBJECT(view->group), "lattice-pushers-view", view, view_release);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(view->group));

	form = adw_preferences_group_new();
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(form));
	view->url = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->url), "Gateway (https://\xe2\x80\xa6/_matrix/push/v1/notify)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(form), view->url);
	view->key = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->key), "Push key (UnifiedPush: the endpoint)");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(form), view->key);
	view->device = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->device), "Device name");
	gtk_editable_set_text(GTK_EDITABLE(view->device), g_get_host_name());
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(form), view->device);
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Add the push gateway");
	button = gtk_button_new_with_label("Add");
	gtk_widget_add_css_class(button, "suggested-action");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	g_signal_connect(button, "clicked", G_CALLBACK(on_add), view);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(form), row);
	reload(view);
}
