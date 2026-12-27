/* lattice-gtk-account-admin.c - account settings and sign in with QR in the GTK frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 *   Account settings   email addresses (list, add with the mailed link,
 *                      remove), the password (with "sign out other
 *                      sessions"), deactivation behind the typed user id;
 *                      all through liblattice's LatticeAccount admin API
 *   Sign in with QR    one dialog for both sides (LatticeQrLogin): show a
 *                      code, or scan the other device's (image file or
 *                      camera, lattice-gtk-scan.c), then the two-digit
 *                      check code (typed here when this side showed the
 *                      code, shown here when it scanned), then consent in
 *                      the browser.  "Link a new device" (Security &
 *                      Privacy) and "Sign in with a QR code" (the sign-in
 *                      dialog) open it.
 *
 * Every decision is the library's: whether a code may be confirmed, what
 * counts as a confirmed deactivation, which errors mean what.  Untrusted
 * text (addresses, status lines) reaches labels as plain text only.  The
 * QR code is drawn from the library's modules through a paintable that
 * wipes its copy; it is never saved.
 */

#include "lattice-gtk-private.h"

/* ── sign in with QR ─────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeQrLogin    *login;
	AdwDialog         *dialog;      /* weak */
	GtkWidget         *box;
	GtkWidget         *status;
	GtkWidget         *picture;
	GtkWidget         *code_label;
	GtkWidget         *code_entry;
	GtkWidget         *code_button;
	GtkWidget         *user_code;
	GtkWidget         *choices;     /* show / scan buttons */
	GtkWidget         *close_button;
	LatticeAccount    *account;     /* link: open-uri is followed */
	gulong             open_uri_id;
	gulong             notify_id;
	gboolean           started;
} QrView;

static void
qr_view_free(
	gpointer data
){
	QrView *view = data;

	if (view->notify_id != 0)
		g_signal_handler_disconnect(view->login, view->notify_id);
	if (view->account != NULL && view->open_uri_id != 0)
		g_signal_handler_disconnect(view->account, view->open_uri_id);
	/* closing the dialog ends an attempt still running */
	lattice_qr_login_cancel(view->login);
	g_object_set_data(G_OBJECT(view->login), "lattice-qr-view", NULL);
	g_clear_object(&view->account);
	g_clear_object(&view->login);
	g_free(view);
}

/* Redraws everything from the attempt's state. */
static void
qr_update(
	QrView *view
){
	LatticeQrLoginState state;
	g_autoptr(GBytes) modules = NULL;
	guint width;
	const gchar *text;

	state = lattice_qr_login_get_state(view->login);
	text = lattice_qr_login_get_status_text(view->login);
	gtk_label_set_text(GTK_LABEL(view->status), text != NULL ? text
	                   : (lattice_qr_login_get_is_new_device(view->login)
	                      ? "Show a code to scan with a device that is already signed in, or scan the code it shows."
	                      : "Show a code to scan with the new device, or scan the code it shows."));

	/* the code: only while it is shown */
	modules = lattice_qr_login_get_qr_modules(view->login, &width);
	if (state == LATTICE_QR_LOGIN_STATE_SHOWING && modules != NULL)
	{
		g_autoptr(GdkPaintable) paintable = lattice_gtk_qr_paintable_new(modules, width);

		gtk_picture_set_paintable(GTK_PICTURE(view->picture), paintable);
		gtk_widget_set_visible(view->picture, TRUE);
	}
	else
	{
		gtk_picture_set_paintable(GTK_PICTURE(view->picture), NULL);
		gtk_widget_set_visible(view->picture, FALSE);
	}

	/* the check code: typed (this side showed the code) or shown (it scanned) */
	gtk_widget_set_visible(view->code_entry, state == LATTICE_QR_LOGIN_STATE_CONFIRM_CODE);
	gtk_widget_set_visible(view->code_button, state == LATTICE_QR_LOGIN_STATE_CONFIRM_CODE);
	if (state == LATTICE_QR_LOGIN_STATE_SHOW_CODE || (state == LATTICE_QR_LOGIN_STATE_SHOWING &&
	                                                   g_getenv("LATTICE_SCREENSHOT") != NULL))
	{
		g_autofree gchar *code = g_strdup_printf("%02u", lattice_qr_login_get_check_code(view->login));

		gtk_label_set_text(GTK_LABEL(view->code_label), code);
		gtk_widget_set_visible(view->code_label, state == LATTICE_QR_LOGIN_STATE_SHOW_CODE);
	}
	else
		gtk_widget_set_visible(view->code_label, FALSE);
	if (lattice_qr_login_get_user_code(view->login) != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("The approval page should show the code %s",
		                                         lattice_qr_login_get_user_code(view->login));

		gtk_label_set_text(GTK_LABEL(view->user_code), line);
		gtk_widget_set_visible(view->user_code, TRUE);
	}
	gtk_widget_set_visible(view->choices, state == LATTICE_QR_LOGIN_STATE_IDLE);
	gtk_button_set_label(GTK_BUTTON(view->close_button),
	                     (state == LATTICE_QR_LOGIN_STATE_DONE || state == LATTICE_QR_LOGIN_STATE_FAILED)
	                     ? "Close" : "Cancel");
}

static void
on_qr_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	qr_update(user_data);
}

static void
on_qr_finished(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *backend = user_data;
	LatticeQrLogin *login = LATTICE_QR_LOGIN(source);
	g_autoptr(GError) error = NULL;

	if (!lattice_qr_login_finish(login, result, &error))
		return;   /* the dialog shows the status line */
	if (lattice_qr_login_get_is_new_device(login))
	{
		lattice_gtk_toast(backend, "Signed in with a QR code");
		if (backend->login != NULL)
			adw_dialog_force_close(backend->login);
	}
	else
		lattice_gtk_toast(backend, "The new device is signed in");
}

static void
qr_start(
	QrView *view,
	GBytes *scanned
){
	if (view->started)
		return;
	view->started = TRUE;
	lattice_qr_login_start_async(view->login, scanned, NULL, on_qr_finished, view->backend);
	qr_update(view);
}

static void
on_qr_show(
	GtkButton *button,
	gpointer   user_data
){
	qr_start(user_data, NULL);
}

static void
on_qr_scan_file(
	GtkButton *button,
	gpointer   user_data
){
	QrView *view = user_data;

	lattice_gtk_scan_file(view->backend, G_OBJECT(view->login));
}

static void
on_qr_scan_camera(
	GtkButton *button,
	gpointer   user_data
){
	QrView *view = user_data;

	lattice_gtk_scan_camera(view->backend, G_OBJECT(view->login));
}

/**
 * lattice_gtk_qr_login_scanned:
 * @self: the backend
 * @login: the attempt the scan was for
 * @payload: the decoded code
 *
 * lattice-gtk-scan.c read the other device's code: start with it.
 */
void
lattice_gtk_qr_login_scanned(
	LatticeGtkBackend *self,
	LatticeQrLogin    *login,
	GBytes            *payload
){
	QrView *view;

	view = g_object_get_data(G_OBJECT(login), "lattice-qr-view");
	if (view == NULL || view->started)
	{
		lattice_gtk_toast(self, "That sign-in is no longer open");
		return;
	}
	qr_start(view, payload);
}

static void
on_qr_confirm(
	GtkWidget *widget,
	gpointer   user_data
){
	QrView *view = user_data;
	const gchar *text;
	gchar *end;
	guint64 code;
	g_autoptr(GError) error = NULL;

	text = gtk_editable_get_text(GTK_EDITABLE(view->code_entry));
	code = g_ascii_strtoull(text, &end, 10);
	if (text[0] == '\0' || *end != '\0' || code > 99)
	{
		lattice_gtk_toast(view->backend, "Type the two digits the other device shows");
		return;
	}
	if (!lattice_qr_login_confirm_check_code(view->login, (guint)code, &error))
		lattice_gtk_toast(view->backend, error->message);
}

static void
on_qr_close(
	GtkButton *button,
	gpointer   user_data
){
	QrView *view = user_data;

	if (view->dialog != NULL)
		adw_dialog_close(view->dialog);
}

/* Existing device: the consent page for the new device. */
static void
on_qr_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	QrView *view = user_data;
	g_autoptr(GtkUriLauncher) launcher = NULL;

	launcher = gtk_uri_launcher_new(uri);
	gtk_uri_launcher_launch(launcher, GTK_WINDOW(view->backend->window), NULL, NULL, NULL);
}

static GtkWidget *
pill(
	const gchar *label,
	gboolean     suggested
){
	GtkWidget *button = gtk_button_new_with_label(label);

	gtk_widget_add_css_class(button, "pill");
	if (suggested)
		gtk_widget_add_css_class(button, "suggested-action");
	return button;
}

/**
 * lattice_gtk_qr_login_show:
 * @self: the backend
 * @login: (transfer none): the attempt (either side, or the demo's)
 *
 * The sign-in-with-QR dialog.
 */
void
lattice_gtk_qr_login_show(
	LatticeGtkBackend *self,
	LatticeQrLogin    *login
){
	QrView *view;
	GtkWidget *toolbar;
	GtkWidget *header;
	GtkWidget *row;
	GtkWidget *button;
	gboolean new_device;

	new_device = lattice_qr_login_get_is_new_device(login);
	view = g_new0(QrView, 1);
	view->backend = self;
	view->login = g_object_ref(login);
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, new_device ? "Sign in with a QR code" : "Link a new device");
	adw_dialog_set_content_width(view->dialog, 460);
	g_object_add_weak_pointer(G_OBJECT(view->dialog), (gpointer *)&view->dialog);

	view->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
	/* the code, 280 px and its frame, fits the narrowest phone */
	gtk_widget_set_margin_start(view->box, 12);
	gtk_widget_set_margin_end(view->box, 12);
	gtk_widget_set_margin_bottom(view->box, 12);
	view->status = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(view->status), TRUE);
	gtk_label_set_justify(GTK_LABEL(view->status), GTK_JUSTIFY_CENTER);
	gtk_box_append(GTK_BOX(view->box), view->status);

	view->picture = gtk_picture_new();
	gtk_picture_set_can_shrink(GTK_PICTURE(view->picture), FALSE);
	gtk_widget_set_size_request(view->picture, 280, 280);
	gtk_widget_set_halign(view->picture, GTK_ALIGN_CENTER);
	gtk_widget_add_css_class(view->picture, "lattice-qr");
	gtk_box_append(GTK_BOX(view->box), view->picture);

	view->code_label = gtk_label_new(NULL);
	gtk_widget_add_css_class(view->code_label, "title-1");
	gtk_widget_add_css_class(view->code_label, "monospace");
	gtk_box_append(GTK_BOX(view->box), view->code_label);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
	view->code_entry = gtk_entry_new();
	gtk_entry_set_max_length(GTK_ENTRY(view->code_entry), 2);
	gtk_entry_set_input_purpose(GTK_ENTRY(view->code_entry), GTK_INPUT_PURPOSE_DIGITS);
	gtk_entry_set_placeholder_text(GTK_ENTRY(view->code_entry), "00");
	gtk_editable_set_width_chars(GTK_EDITABLE(view->code_entry), 4);
	g_signal_connect(view->code_entry, "activate", G_CALLBACK(on_qr_confirm), view);
	gtk_box_append(GTK_BOX(row), view->code_entry);
	view->code_button = pill("Confirm", TRUE);
	g_signal_connect(view->code_button, "clicked", G_CALLBACK(on_qr_confirm), view);
	gtk_box_append(GTK_BOX(row), view->code_button);
	gtk_box_append(GTK_BOX(view->box), row);
	view->user_code = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(view->user_code), TRUE);
	gtk_widget_add_css_class(view->user_code, "dim-label");
	gtk_widget_set_visible(view->user_code, FALSE);
	gtk_box_append(GTK_BOX(view->box), view->user_code);

	/* how to start: show here, or scan theirs */
	view->choices = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_halign(view->choices, GTK_ALIGN_CENTER);
	button = pill("Show a QR code", TRUE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_qr_show), view);
	gtk_box_append(GTK_BOX(view->choices), button);
	if (lattice_qr_can_decode())
	{
		button = pill("Scan their code from an image\xe2\x80\xa6", FALSE);
		g_signal_connect(button, "clicked", G_CALLBACK(on_qr_scan_file), view);
		gtk_box_append(GTK_BOX(view->choices), button);
	}
	if (lattice_gtk_scan_camera_available())
	{
		button = pill("Scan their code with the camera", FALSE);
		g_signal_connect(button, "clicked", G_CALLBACK(on_qr_scan_camera), view);
		gtk_box_append(GTK_BOX(view->choices), button);
	}
	gtk_box_append(GTK_BOX(view->box), view->choices);
	view->close_button = pill("Cancel", FALSE);
	gtk_widget_set_halign(view->close_button, GTK_ALIGN_CENTER);
	g_signal_connect(view->close_button, "clicked", G_CALLBACK(on_qr_close), view);
	gtk_widget_set_margin_top(view->close_button, 12);
	gtk_widget_set_margin_bottom(view->close_button, 18);

	toolbar = adw_toolbar_view_new();
	header = adw_header_bar_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), header);
	/* the code scrolls on a small screen, the button stays */
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), lattice_gtk_dialog_scroller_new(view->box));
	adw_toolbar_view_add_bottom_bar(ADW_TOOLBAR_VIEW(toolbar), view->close_button);
	adw_dialog_set_child(view->dialog, toolbar);

	if (!new_device && lattice_qr_login_get_account(login) != NULL)
	{
		view->account = g_object_ref(lattice_qr_login_get_account(login));
		view->open_uri_id = g_signal_connect(view->account, "open-uri", G_CALLBACK(on_qr_open_uri), view);
	}
	view->notify_id = g_signal_connect(login, "notify", G_CALLBACK(on_qr_notify), view);
	/* the demo is already showing its stand-in code */
	view->started = lattice_qr_login_get_state(login) != LATTICE_QR_LOGIN_STATE_IDLE;
	g_object_set_data(G_OBJECT(login), "lattice-qr-view", view);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-qr-view", view, qr_view_free);
	qr_update(view);
	adw_dialog_present(view->dialog, self->window);
}

/**
 * lattice_gtk_link_device_show:
 * @self: the backend
 *
 * "Link a new device" for the active account (the demo shows its
 * stand-in code).
 */
void
lattice_gtk_link_device_show(
	LatticeGtkBackend *self
){
	g_autoptr(LatticeQrLogin) login = NULL;
	g_autoptr(GError) error = NULL;
	LatticeAccount *account;

	if (lattice_app_get_demo(self->app))
		login = lattice_qr_login_new_demo(FALSE);
	else
	{
		account = lattice_app_get_active_account(self->app);
		if (account == NULL)
		{
			lattice_gtk_toast(self, "Sign in first");
			return;
		}
		login = lattice_qr_login_new_link(account, &error);
		if (login == NULL)
		{
			lattice_gtk_toast(self, error->message);
			return;
		}
	}
	lattice_gtk_qr_login_show(self, login);
}

/* ── account settings ────────────────────────────────────────────────── */

typedef struct
{
	LatticeGtkBackend *backend;
	LatticeAccount    *account;
	AdwDialog         *dialog;      /* weak */
	GtkWidget         *page;
	GtkWidget         *emails;      /* AdwPreferencesGroup */
	GPtrArray         *email_rows;
	GtkWidget         *email_entry;
	GtkWidget         *pending_row;
	GtkWidget         *password;
	GtkWidget         *password_again;
	GtkWidget         *sign_out_others;
} AdminView;

static void admin_reload_emails(AdminView *view);

/* The view lives while the dialog or an operation needs it (g_rc_box). */
static void
admin_view_clear(
	gpointer data
){
	AdminView *view = data;

	g_ptr_array_unref(view->email_rows);
	g_clear_object(&view->account);
}

static void
admin_view_release(
	gpointer data
){
	g_rc_box_release_full(data, admin_view_clear);
}

/* The toast after an operation (the callback above cannot know which). */
static void
on_admin_toast(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AdminView *view = user_data;
	g_autoptr(GError) error = NULL;
	const gchar *text;

	text = g_object_get_data(G_OBJECT(view->backend->window), "lattice-admin-pending-toast");
	if (!lattice_account_admin_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_gtk_toast(view->backend, error->message);
	}
	else if (text != NULL)
		lattice_gtk_toast(view->backend, text);
	if (view->dialog != NULL)
		admin_reload_emails(view);
	admin_view_release(view);
}

static void
admin_run_toast(
	AdminView   *view,
	const gchar *toast
){
	g_object_set_data_full(G_OBJECT(view->backend->window), "lattice-admin-pending-toast", g_strdup(toast), g_free);
}

static void
on_email_remove(
	GtkButton *button,
	gpointer   user_data
){
	AdminView *view = user_data;

	admin_run_toast(view, "Address removed");
	lattice_account_remove_3pid_async(view->account, g_object_get_data(G_OBJECT(button), "lattice-medium"),
	                                  g_object_get_data(G_OBJECT(button), "lattice-address"), NULL, on_admin_toast,
	                                  g_rc_box_acquire(view));
}

static void
on_3pids(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AdminView *view = user_data;
	g_autoptr(GListModel) list = NULL;
	g_autoptr(GError) error = NULL;
	guint i;

	list = lattice_account_list_3pids_finish(LATTICE_ACCOUNT(source), result, &error);
	if (view->dialog == NULL)
	{
		admin_view_release(view);
		return;
	}
	for (i = 0; i < view->email_rows->len; i++)
		adw_preferences_group_remove(ADW_PREFERENCES_GROUP(view->emails), view->email_rows->pdata[i]);
	g_ptr_array_set_size(view->email_rows, 0);
	if (list == NULL)
	{
		GtkWidget *row = adw_action_row_new();

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), error->message);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(view->emails), row);
		g_ptr_array_add(view->email_rows, row);
		admin_view_release(view);
		return;
	}
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(LatticeThirdPartyId) id = g_list_model_get_item(list, i);
		GtkWidget *row = adw_action_row_new();
		GtkWidget *button;

		adw_preferences_row_set_use_markup(ADW_PREFERENCES_ROW(row), FALSE);
		adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), lattice_third_party_id_get_address(id));
		adw_action_row_set_subtitle(ADW_ACTION_ROW(row), g_strcmp0(lattice_third_party_id_get_medium(id), "email") == 0
		                                                 ? "Email" : "Phone");
		button = gtk_button_new_from_icon_name("user-trash-symbolic");
		gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_set_tooltip_text(button, "Remove");
		g_object_set_data_full(G_OBJECT(button), "lattice-medium", g_strdup(lattice_third_party_id_get_medium(id)),
		                       g_free);
		g_object_set_data_full(G_OBJECT(button), "lattice-address",
		                       g_strdup(lattice_third_party_id_get_address(id)), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_email_remove), view);
		adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
		adw_preferences_group_add(ADW_PREFERENCES_GROUP(view->emails), row);
		g_ptr_array_add(view->email_rows, row);
	}
	gtk_widget_set_visible(view->pending_row, lattice_account_get_email_pending(view->account));
	admin_view_release(view);
}

static void
admin_reload_emails(
	AdminView *view
){
	gtk_widget_set_visible(view->pending_row, lattice_account_get_email_pending(view->account));
	lattice_account_list_3pids_async(view->account, NULL, on_3pids, g_rc_box_acquire(view));
}

static void
on_email_add(
	GtkWidget *widget,
	gpointer   user_data
){
	AdminView *view = user_data;

	admin_run_toast(view, "Check your mail and open the link, then press Confirm");
	lattice_account_request_email_async(view->account, gtk_editable_get_text(GTK_EDITABLE(view->email_entry)), NULL,
	                                    on_admin_toast, g_rc_box_acquire(view));
}

static void
on_email_confirm(
	GtkButton *button,
	gpointer   user_data
){
	AdminView *view = user_data;

	admin_run_toast(view, "Address added");
	lattice_account_confirm_email_async(view->account, NULL, on_admin_toast, g_rc_box_acquire(view));
}

static void
on_email_cancel(
	GtkButton *button,
	gpointer   user_data
){
	AdminView *view = user_data;

	lattice_account_cancel_email(view->account);
	gtk_widget_set_visible(view->pending_row, FALSE);
}

static void
on_password_change(
	GtkButton *button,
	gpointer   user_data
){
	AdminView *view = user_data;
	const gchar *one;
	const gchar *two;

	one = gtk_editable_get_text(GTK_EDITABLE(view->password));
	two = gtk_editable_get_text(GTK_EDITABLE(view->password_again));
	if (g_strcmp0(one, two) != 0)
	{
		lattice_gtk_toast(view->backend, "The two passwords differ");
		return;
	}
	admin_run_toast(view, "Password changed");
	lattice_account_change_password_async(view->account, one,
	                                      adw_switch_row_get_active(ADW_SWITCH_ROW(view->sign_out_others)), NULL,
	                                      on_admin_toast, g_rc_box_acquire(view));
	/* the entries forget it at once (GTK's own buffers are not wiped) */
	gtk_editable_set_text(GTK_EDITABLE(view->password), "");
	gtk_editable_set_text(GTK_EDITABLE(view->password_again), "");
}

/* ── deactivation ────────────────────────────────────────────────────── */

static void
on_deactivate_typed(
	GtkEditable *entry,
	gpointer     user_data
){
	AdwAlertDialog *dialog = ADW_ALERT_DIALOG(user_data);
	LatticeAccount *account = g_object_get_data(G_OBJECT(dialog), "lattice-account");

	adw_alert_dialog_set_response_enabled(dialog, "deactivate",
	                                      lattice_account_deactivation_confirmed(account,
	                                                                             gtk_editable_get_text(entry)));
}

static void
on_deactivated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeGtkBackend *backend = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_account_admin_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			lattice_gtk_toast(backend, error->message);
		return;
	}
	lattice_gtk_toast(backend, "The account was deactivated and signed out");
}

static void
on_deactivate_response(
	AdwAlertDialog *dialog,
	const gchar    *response,
	gpointer        user_data
){
	AdminView *view = user_data;
	GtkWidget *entry = g_object_get_data(G_OBJECT(dialog), "lattice-entry");
	GtkWidget *erase = g_object_get_data(G_OBJECT(dialog), "lattice-erase");

	if (g_strcmp0(response, "deactivate") != 0)
		return;
	/* the library checks the typed id again; nothing is sent without it */
	lattice_account_deactivate_async(view->account, gtk_editable_get_text(GTK_EDITABLE(entry)),
	                                 gtk_check_button_get_active(GTK_CHECK_BUTTON(erase)), NULL, on_deactivated,
	                                 view->backend);
	if (view->dialog != NULL)
		adw_dialog_force_close(view->dialog);
}

static void
on_deactivate(
	GtkButton *button,
	gpointer   user_data
){
	AdminView *view = user_data;
	AdwDialog *dialog;
	GtkWidget *box;
	GtkWidget *entry;
	GtkWidget *erase;
	g_autofree gchar *body = NULL;

	body = g_strdup_printf("Nobody will be able to sign in to %s again, and the id cannot be registered again. "
	                       "Type your full user id to confirm.", lattice_account_get_user_id(view->account));
	dialog = adw_alert_dialog_new("Deactivate your account?", body);
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	entry = gtk_entry_new();
	gtk_entry_set_placeholder_text(GTK_ENTRY(entry), lattice_account_get_user_id(view->account));
	gtk_box_append(GTK_BOX(box), entry);
	erase = gtk_check_button_new_with_label("Also ask the server to erase my messages");
	gtk_box_append(GTK_BOX(box), erase);
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), box);
	adw_alert_dialog_add_responses(ADW_ALERT_DIALOG(dialog), "cancel", "Cancel", "deactivate", "Deactivate", NULL);
	adw_alert_dialog_set_response_appearance(ADW_ALERT_DIALOG(dialog), "deactivate", ADW_RESPONSE_DESTRUCTIVE);
	adw_alert_dialog_set_response_enabled(ADW_ALERT_DIALOG(dialog), "deactivate", FALSE);
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "cancel");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "cancel");
	g_object_set_data_full(G_OBJECT(dialog), "lattice-account", g_object_ref(view->account), g_object_unref);
	g_object_set_data(G_OBJECT(dialog), "lattice-entry", entry);
	g_object_set_data(G_OBJECT(dialog), "lattice-erase", erase);
	g_signal_connect(entry, "changed", G_CALLBACK(on_deactivate_typed), dialog);
	g_signal_connect(dialog, "response", G_CALLBACK(on_deactivate_response), view);
	adw_dialog_present(dialog, view->backend->window);
}

static GtkWidget *
suffix_button(
	GtkWidget   *row,
	const gchar *label,
	const gchar *css,
	GCallback    callback,
	gpointer     data
){
	GtkWidget *button = gtk_button_new_with_label(label);

	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	if (css != NULL)
		gtk_widget_add_css_class(button, css);
	g_signal_connect(button, "clicked", callback, data);
	adw_action_row_add_suffix(ADW_ACTION_ROW(row), button);
	return button;
}

/**
 * lattice_gtk_account_admin_show:
 * @self: the backend
 *
 * Account settings for the active account: email addresses, password,
 * deactivation.
 */
void
lattice_gtk_account_admin_show(
	LatticeGtkBackend *self
){
	AdminView *view;
	LatticeAccount *account;
	GtkWidget *toolbar;
	GtkWidget *group;
	GtkWidget *row;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		lattice_gtk_toast(self, "Sign in to change account settings");
		return;
	}
	view = g_rc_box_new0(AdminView);
	view->backend = self;
	view->account = g_object_ref(account);
	view->email_rows = g_ptr_array_new();
	view->dialog = adw_dialog_new();
	adw_dialog_set_title(view->dialog, "Account settings");
	adw_dialog_set_content_width(view->dialog, 620);
	adw_dialog_set_content_height(view->dialog, 680);
	g_object_add_weak_pointer(G_OBJECT(view->dialog), (gpointer *)&view->dialog);
	view->page = adw_preferences_page_new();

	/* email addresses */
	view->emails = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(view->emails), "Email addresses");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(view->emails),
	                                      "Used to reset your password and, if you allow it, to be found.");
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(view->page), ADW_PREFERENCES_GROUP(view->emails));
	group = adw_preferences_group_new();
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(view->page), ADW_PREFERENCES_GROUP(group));
	view->email_entry = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->email_entry), "Add an email address");
	adw_entry_row_set_show_apply_button(ADW_ENTRY_ROW(view->email_entry), TRUE);
	g_signal_connect(view->email_entry, "apply", G_CALLBACK(on_email_add), view);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->email_entry);
	view->pending_row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->pending_row), "Open the link in the mail, then confirm");
	suffix_button(view->pending_row, "Confirm", "suggested-action", G_CALLBACK(on_email_confirm), view);
	suffix_button(view->pending_row, "Cancel", NULL, G_CALLBACK(on_email_cancel), view);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->pending_row);

	/* password */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Password");
	adw_preferences_group_set_description(ADW_PREFERENCES_GROUP(group),
	                                      "Your current password is asked for when you change it.");
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(view->page), ADW_PREFERENCES_GROUP(group));
	view->password = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->password), "New password");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->password);
	view->password_again = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->password_again), "New password again");
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->password_again);
	view->sign_out_others = adw_switch_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(view->sign_out_others), "Sign out every other session");
	adw_switch_row_set_active(ADW_SWITCH_ROW(view->sign_out_others), TRUE);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), view->sign_out_others);
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Change the password");
	suffix_button(row, "Change", "suggested-action", G_CALLBACK(on_password_change), view);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

	/* push gateways (lattice-gtk-pushers.c) */
	lattice_gtk_pushers_add_groups(self, account, view->page);

	/* deactivation */
	group = adw_preferences_group_new();
	adw_preferences_group_set_title(ADW_PREFERENCES_GROUP(group), "Deactivate account");
	adw_preferences_page_add(ADW_PREFERENCES_PAGE(view->page), ADW_PREFERENCES_GROUP(group));
	row = adw_action_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(row), "Deactivate this account");
	adw_action_row_set_subtitle(ADW_ACTION_ROW(row), "Permanent: it cannot be undone");
	suffix_button(row, "Deactivate\xe2\x80\xa6", "destructive-action", G_CALLBACK(on_deactivate), view);
	adw_preferences_group_add(ADW_PREFERENCES_GROUP(group), row);

	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), view->page);
	adw_dialog_set_child(view->dialog, toolbar);
	g_object_set_data_full(G_OBJECT(view->dialog), "lattice-admin-view", view, admin_view_release);
	admin_reload_emails(view);
	adw_dialog_present(view->dialog, self->window);
}
