/* lattice-gtk-export.c - "Export chat…": format, range, media; the plaintext question
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A dialog over liblattice's lattice_room_export_async(): the format (org
 * for notes, JSON, HTML, plain text), how many days back, whether
 * attachments are downloaded beside the file and whether state events are
 * included, then a save dialog.  For an end-to-end encrypted room the library refuses
 * with LATTICE_ERROR_NEEDS_CONFIRMATION first; its message is shown in an
 * alert and the export runs again, confirmed, only after "Export".
 * Opened from the room menu and from /export.
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend    *backend;
	gchar                *room_id;
	AdwDialog            *dialog;       /* weak */
	GtkWidget            *format_row;   /* AdwComboRow */
	GtkWidget            *media_row;    /* AdwSwitchRow */
	GtkWidget            *state_row;    /* AdwSwitchRow */
	GtkWidget            *days_row;     /* AdwSpinRow */
	GtkWidget            *button;
	gchar                *path;
	LatticeExportOptions *options;
	LatticeExportFormat   format;
} ExportView;

static void
export_view_free(
	gpointer data
){
	ExportView *view = data;

	g_free(view->room_id);
	g_free(view->path);
	g_clear_object(&view->options);
	g_free(view);
}

/* The view lives as long as the dialog object (callbacks hold a ref). */
static ExportView *
view_of(
	GObject *dialog
){
	return g_object_get_data(dialog, "lattice-export-view");
}

static void run_export(GObject *dialog);

static void
on_confirm_response(
	AdwAlertDialog *alert,
	const gchar    *response,
	gpointer        user_data
){
	GObject *dialog = user_data;
	ExportView *view = view_of(dialog);

	if (g_strcmp0(response, "export") == 0 && view->options != NULL)
	{
		lattice_export_options_set_confirmed(view->options, TRUE);
		run_export(dialog);
	}
	else
		gtk_widget_set_sensitive(view->button, TRUE);
	g_object_unref(dialog);
}

static void
on_exported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GObject *dialog = user_data;
	ExportView *view = view_of(dialog);
	g_autoptr(GError) error = NULL;
	guint n = 0;

	if (lattice_room_export_finish(LATTICE_ROOM(source), result, &n, &error))
	{
		g_autofree gchar *base = g_path_get_basename(view->path);
		g_autofree gchar *text = g_strdup_printf("Exported %u events to %s", n, base);

		lattice_gtk_toast(view->backend, text);
		adw_dialog_force_close(ADW_DIALOG(dialog));
	}
	else if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION))
	{
		/* the library's words, and a plain choice */
		AdwDialog *alert = adw_alert_dialog_new("Export plaintext?", error->message);

		adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(alert), "cancel", "Cancel", "export", "Export", NULL);
		adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(alert), "export", ADW_RESPONSE_DESTRUCTIVE);
		adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(alert), "cancel");
		adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(alert), "cancel");
		g_signal_connect(alert, "response", G_CALLBACK(on_confirm_response), g_object_ref(dialog));
		adw_dialog_present(alert, view->backend->window);
	}
	else
	{
		lattice_gtk_toast(view->backend, error->message);
		gtk_widget_set_sensitive(view->button, TRUE);
	}
	g_object_unref(dialog);
}

static void
run_export(
	GObject *dialog
){
	ExportView *view = view_of(dialog);
	LatticeRoom *room;

	room = lattice_app_get_room(view->backend->app, view->room_id);
	if (room == NULL)
	{
		lattice_gtk_toast(view->backend, "The room is gone");
		gtk_widget_set_sensitive(view->button, TRUE);
		return;
	}
	gtk_widget_set_sensitive(view->button, FALSE);
	lattice_room_export_async(room, view->format, view->path, view->options, NULL, on_exported,
	                          g_object_ref(dialog));
}

static void
on_save_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GObject *dialog = user_data;
	ExportView *view = view_of(dialog);
	g_autoptr(GFile) file = NULL;
	g_autofree gchar *path = NULL;
	gint64 days;

	file = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(source), result, NULL);
	path = (file != NULL) ? g_file_get_path(file) : NULL;
	if (path == NULL)
	{
		gtk_widget_set_sensitive(view->button, TRUE);
		g_object_unref(dialog);
		return;
	}
	g_free(view->path);
	view->path = g_steal_pointer(&path);

	/* what the rows say, as the library's options */
	g_clear_object(&view->options);
	view->options = lattice_export_options_new();
	lattice_export_options_set_include_media(view->options,
	                                         adw_switch_row_get_active(ADW_SWITCH_ROW(view->media_row)));
	lattice_export_options_set_include_state(view->options,
	                                         adw_switch_row_get_active(ADW_SWITCH_ROW(view->state_row)));
	days = (gint64)adw_spin_row_get_value(ADW_SPIN_ROW(view->days_row));
	if (days > 0)
		lattice_export_options_set_since(view->options, g_get_real_time() / 1000 - days * 86400 * 1000);
	run_export(dialog);
	g_object_unref(dialog);
}

static void
on_export_clicked(
	GtkButton *button,
	gpointer   user_data
){
	GObject *dialog = user_data;
	ExportView *view = view_of(dialog);
	g_autoptr(GtkFileDialog) chooser = gtk_file_dialog_new();
	g_autofree gchar *name = NULL;
	LatticeRoom *room;

	room = lattice_app_get_room(view->backend->app, view->room_id);
	if (room == NULL)
		return;
	view->format = (LatticeExportFormat)adw_combo_row_get_selected(ADW_COMBO_ROW(view->format_row));
	name = lattice_room_export_suggest_filename(room, view->format);
	gtk_file_dialog_set_title(chooser, "Export chat");
	gtk_file_dialog_set_initial_name(chooser, name);
	gtk_widget_set_sensitive(view->button, FALSE);
	gtk_file_dialog_save(chooser, GTK_WINDOW(view->backend->window), NULL, on_save_chosen, g_object_ref(dialog));
}

/**
 * lattice_gtk_export_show:
 * @self: the backend
 * @room_id: the room to export
 *
 * Opens the export dialog for @room_id.
 */
void
lattice_gtk_export_show(
	LatticeGtkBackend *self,
	const gchar       *room_id
){
	/* in LatticeExportFormat's order: the row's position is the value */
	static const gchar *const formats[] = { "Org (notes)", "JSON (Matrix events)", "HTML (web page)",
	                                        "Plain text (one line per message)", NULL };
	ExportView *view;
	LatticeRoom *room;
	GtkWidget *toolbar;
	GtkWidget *page;
	GtkWidget *group;
	GtkWidget *box;

	room = (room_id != NULL) ? lattice_app_get_room(self->app, room_id) : NULL;
	if (room == NULL)
	{
		lattice_gtk_toast(self, "Exporting needs a room");
		return;
	}
	view = g_new0(ExportView, 1);
	view->backend = self;
	view->room_id = g_strdup(room_id);
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Export chat");
	adw_dialog_set_content_width(view->dialog, 520);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-export-view", view, export_view_free);

	page = adw_preferences_page_new();
	group = adw_preferences_group_new();
	/* a group's title is Pango markup: the room's name (the other person's
	 * display name, in a direct chat) is text, so it is escaped */
	lattice_gtk_group_set_title_plain(group, lattice_room_get_display_name(room));
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Writes the history loaded in this client to one file, readable by "
	                                      "the owner only.");
	view->format_row = adw_combo_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->format_row), "Format");
	adw_combo_row_set_model(ADW_COMBO_ROW(view->format_row), G_LIST_MODEL(gtk_string_list_new(formats)));
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->format_row);
	view->days_row = adw_spin_row_new_with_range(0, 36500, 1);
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->days_row), "Days back");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(view->days_row), "0 exports everything loaded");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->days_row);
	view->media_row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->media_row), "Include media");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(view->media_row),
	                            "Download attachments (decrypted) into a folder beside the file");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->media_row);
	view->state_row = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->state_row), "Include room events");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(view->state_row), "Joins, renames, encryption turned on");
	adw_switch_row_set_active(ADW_SWITCH_ROW(view->state_row), TRUE);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->state_row);
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(group));

	if (lattice_room_export_needs_confirmation(room))
	{
		GtkWidget *warn_group = adw_preferences_group_new();
		GtkWidget *warn = gtk_label_new("This room is end-to-end encrypted. The export is plaintext: you will "
		                                "be asked before it is written.");

		gtk_label_set_wrap(GTK_LABEL(warn), TRUE);
		gtk_label_set_xalign(GTK_LABEL(warn), 0.0f);
		gtk_widget_add_css_class(warn, "warning");
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(warn_group), warn);
		adw_preferences_page_add(ADW_PREFERENCES_PAGE(page), ADW_PREFERENCES_GROUP(warn_group));
	}

	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_box_append(GTK_BOX(box), page);
	gtk_widget_set_vexpand(page, TRUE);
	view->button = gtk_button_new_with_label("Export\xe2\x80\xa6");
	gtk_widget_add_css_class(view->button, "pill");
	gtk_widget_add_css_class(view->button, "suggested-action");
	gtk_widget_set_halign(view->button, GTK_ALIGN_CENTER);
	gtk_widget_set_margin_bottom(view->button, 18);
	g_signal_connect(view->button, "clicked", G_CALLBACK(on_export_clicked), view->dialog);
	gtk_box_append(GTK_BOX(box), view->button);

	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), box);
	adw_dialog_set_child(view->dialog, toolbar);
	adw_dialog_present(view->dialog, self->window);
}
