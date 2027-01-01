/* lattice-gtk-login.c - the sign-in dialog
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * An AdwDialog around an AdwNavigationView, three pages deep:
 *
 *   1. "server"   the homeserver (a name, a user id or a URL); Continue
 *                 asks liblattice to probe it (discovery, login flows,
 *                 OAuth 2.0 metadata);
 *   2. "methods"  exactly what the server offers: a password form, a
 *                 single sign-on button, an OIDC button;
 *   3. "browser"  for SSO and OIDC: the address the library wants opened
 *                 (opened with GtkUriLauncher when LatticeAccount::open-uri
 *                 fires, and shown so it can be copied), until the
 *                 browser comes back to the library's loopback listener.
 *
 * The password leaves the entry straight for the library and the entry
 * is cleared.  Every step can be cancelled (one GCancellable per dialog).
 * Errors are the library's, shown as plain text under the form.
 */

#include "lattice-gtk-private.h"

typedef struct
{
	LatticeGtkBackend *self;
	AdwDialog         *dialog;       /* weak through the dialog's lifetime */
	AdwNavigationView *nav;
	GCancellable      *cancellable;
	LatticeHomeserver *homeserver;
	LatticeAccount    *account;      /* the account signing in */
	GtkWidget         *server_entry;
	GtkWidget         *server_error;
	GtkWidget         *server_spinner;
	GtkWidget         *server_button;
	GtkWidget         *methods_title;
	GtkWidget         *password_group;
	GtkWidget         *user_entry;
	GtkWidget         *password_entry;
	GtkWidget         *sign_in_button;
	GtkWidget         *sso_button;
	GtkWidget         *idp_box;      /* one button per identity provider */
	GtkWidget         *oidc_button;
	GtkWidget         *qr_button;    /* sign in with QR (MSC4108) */
	GtkWidget         *none_label;
	GtkWidget         *methods_error;
	GtkWidget         *uri_label;
	GtkWidget         *browser_error;
	gulong             open_uri_id;
} Login;

static void
login_free(
	gpointer data
){
	Login *login;

	login = data;
	g_cancellable_cancel(login->cancellable);
	g_clear_object(&login->cancellable);
	if (login->account != NULL && login->open_uri_id != 0)
		g_signal_handler_disconnect(login->account, login->open_uri_id);
	g_clear_object(&login->account);
	g_clear_object(&login->homeserver);
	g_free(login);
}

/* Plain text in a label (never markup: server names and errors are untrusted). */
static void
show_error(
	GtkWidget   *label,
	const gchar *text
){
	gtk_label_set_text(GTK_LABEL(label), text != NULL ? text : "");
	gtk_widget_set_visible(label, text != NULL);
}

static GtkWidget *
error_label(void)
{
	GtkWidget *label;

	label = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "error");
	gtk_widget_set_visible(label, FALSE);
	return label;
}

/* Every step is busy at once or not at all. */
static void
set_busy(
	Login    *login,
	gboolean  busy
){
	gtk_widget_set_sensitive(login->server_button, !busy);
	gtk_widget_set_visible(login->server_spinner, busy);
	gtk_widget_set_sensitive(login->sign_in_button, !busy);
	gtk_widget_set_sensitive(login->sso_button, !busy);
	gtk_widget_set_sensitive(login->idp_box, !busy);
	gtk_widget_set_sensitive(login->oidc_button, !busy);
	gtk_widget_set_sensitive(login->qr_button, !busy);
}

/* A fresh cancellable for the next step. */
static GCancellable *
next_cancellable(
	Login *login
){
	g_cancellable_cancel(login->cancellable);
	g_clear_object(&login->cancellable);
	login->cancellable = g_cancellable_new();
	return login->cancellable;
}

/* ── signing in ──────────────────────────────────────────────────────── */

static void
on_logged_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Login *login;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *label = NULL;

	login = user_data;
	if (!lattice_account_login_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || login->dialog == NULL)
			return;
		set_busy(login, FALSE);
		adw_navigation_view_pop_to_tag(login->nav, "methods");
		show_error(login->methods_error, error->message);
		g_clear_object(&login->account);
		return;
	}
	label = lattice_account_get_label(LATTICE_ACCOUNT(source));
	if (login->dialog != NULL)
	{
		g_autofree gchar *text = g_strdup_printf("Signed in as %s", label);

		lattice_gtk_toast(login->self, text);
		adw_dialog_force_close(login->dialog);
	}
}

/* The library wants the browser: open it, and show the address. */
static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	Login *login;
	g_autoptr(GtkUriLauncher) launcher = NULL;

	(void)account;
	login = user_data;
	gtk_label_set_text(GTK_LABEL(login->uri_label), uri);
	launcher = gtk_uri_launcher_new(uri);
	gtk_uri_launcher_launch(launcher, GTK_WINDOW(login->self->window), NULL, NULL, NULL);
}

/* A new account for the probed homeserver, ready for one sign-in. */
static gboolean
begin_account(
	Login     *login,
	GtkWidget *error_target
){
	g_autoptr(GError) error = NULL;

	if (login->account != NULL && login->open_uri_id != 0)
		g_signal_handler_disconnect(login->account, login->open_uri_id);
	login->open_uri_id = 0;
	g_clear_object(&login->account);
	login->account = lattice_account_manager_new_account(lattice_app_get_accounts(login->self->app),
	                                                      lattice_homeserver_get_base_url(login->homeserver), &error);
	if (login->account == NULL)
	{
		show_error(error_target, error->message);
		return FALSE;
	}
	login->open_uri_id = g_signal_connect(login->account, "open-uri", G_CALLBACK(on_open_uri), login);
	show_error(error_target, NULL);
	return TRUE;
}

static void
on_password_sign_in(
	GtkWidget *widget,
	gpointer   user_data
){
	Login *login;
	g_autofree gchar *password = NULL;
	const gchar *user;

	(void)widget;
	login = user_data;
	user = gtk_editable_get_text(GTK_EDITABLE(login->user_entry));
	password = g_strdup(gtk_editable_get_text(GTK_EDITABLE(login->password_entry)));
	gtk_editable_set_text(GTK_EDITABLE(login->password_entry), "");
	if (!begin_account(login, login->methods_error))
	{
		lattice_secret_free(g_steal_pointer(&password));
		return;
	}
	set_busy(login, TRUE);
	lattice_account_login_password_async(login->account, user, password, next_cancellable(login), on_logged_in,
	                                     login);
	lattice_secret_free(g_steal_pointer(&password));
}

static void
on_browser_sign_in(
	GtkButton *button,
	gpointer   user_data
){
	Login *login;
	gboolean oidc;

	login = user_data;
	oidc = GTK_WIDGET(button) == login->oidc_button;
	if (!begin_account(login, login->methods_error))
		return;
	set_busy(login, TRUE);
	gtk_label_set_text(GTK_LABEL(login->uri_label), "Preparing\xe2\x80\xa6");
	adw_navigation_view_push_by_tag(login->nav, "browser");
	if (oidc)
		lattice_account_login_oidc_async(login->account, next_cancellable(login), on_logged_in, login);
	else
		/* an identity provider's button carries its id; the generic one none */
		lattice_account_login_sso_async(login->account, g_object_get_data(G_OBJECT(button), "lattice-idp"),
		                                next_cancellable(login), on_logged_in, login);
}

static void
on_browser_cancel(
	GtkButton *button,
	gpointer   user_data
){
	Login *login;

	(void)button;
	login = user_data;
	g_cancellable_cancel(login->cancellable);
	set_busy(login, FALSE);
	adw_navigation_view_pop_to_tag(login->nav, "methods");
}

static void
on_browser_reopen(
	GtkButton *button,
	gpointer   user_data
){
	Login *login;
	const gchar *uri;

	(void)button;
	login = user_data;
	uri = (login->account != NULL) ? lattice_account_get_pending_uri(login->account) : NULL;
	if (uri != NULL)
		on_open_uri(login->account, uri, login);
}

/* ── probing ─────────────────────────────────────────────────────────── */

static GtkWidget *wide_button(const gchar *label, gboolean suggested);

/* "Sign in with a QR code": another, signed-in device approves this one. */
static void
on_qr_sign_in(
	GtkButton *button,
	gpointer   user_data
){
	Login *login = user_data;
	g_autoptr(LatticeQrLogin) qr = NULL;
	g_autoptr(GError) error = NULL;

	if (login->homeserver == NULL)
		return;
	qr = lattice_qr_login_new_sign_in(lattice_app_get_accounts(login->self->app),
	                                  lattice_homeserver_get_base_url(login->homeserver), &error);
	if (qr == NULL)
	{
		show_error(login->methods_error, error->message);
		return;
	}
	lattice_gtk_qr_login_show(login->self, qr);
}

/*
 * fill_idps:
 *
 * SSO: one button per identity provider the server lists (names are the
 * server's: plain text), or the generic button when it lists none.
 */
static void
fill_idps(
	Login             *login,
	LatticeHomeserver *homeserver
){
	GListModel *idps;
	GtkWidget *child;
	guint i;
	guint n;

	while ((child = gtk_widget_get_first_child(login->idp_box)) != NULL)
		gtk_box_remove(GTK_BOX(login->idp_box), child);
	idps = lattice_homeserver_get_identity_providers(homeserver);
	n = lattice_homeserver_supports_sso(homeserver) ? g_list_model_get_n_items(idps) : 0;
	for (i = 0; i < n; i++)
	{
		g_autoptr(LatticeIdentityProvider) idp = g_list_model_get_item(idps, i);
		g_autofree gchar *text = g_strdup_printf("Continue with %s", lattice_identity_provider_get_name(idp));
		GtkWidget *button = wide_button(text, FALSE);

		g_object_set_data_full(G_OBJECT(button), "lattice-idp", g_strdup(lattice_identity_provider_get_id(idp)),
		                       g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_browser_sign_in), login);
		gtk_box_append(GTK_BOX(login->idp_box), button);
	}
	gtk_widget_set_visible(login->idp_box, n > 0);
	gtk_widget_set_visible(login->sso_button, lattice_homeserver_supports_sso(homeserver) && n == 0);
}

static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Login *login;
	g_autoptr(GError) error = NULL;
	LatticeHomeserver *homeserver;
	g_autofree gchar *title = NULL;
	gboolean any;

	login = user_data;
	homeserver = lattice_account_manager_probe_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	if (homeserver == NULL)
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) || login->dialog == NULL)
			return;
		set_busy(login, FALSE);
		show_error(login->server_error, error->message);
		return;
	}
	set_busy(login, FALSE);
	g_clear_object(&login->homeserver);
	login->homeserver = homeserver;
	if (login->self->smoke && g_getenv("LATTICE_GUI_SMOKE_USER") != NULL)
	{
		/* make gui-smoke: the scripted mock's user, signing in by itself */
		gtk_editable_set_text(GTK_EDITABLE(login->user_entry), g_getenv("LATTICE_GUI_SMOKE_USER"));
		gtk_editable_set_text(GTK_EDITABLE(login->password_entry),
		                      g_getenv("LATTICE_GUI_SMOKE_PASSWORD") != NULL ? g_getenv("LATTICE_GUI_SMOKE_PASSWORD")
		                                                                     : "");
	}

	/* the methods page offers exactly what the server does */
	title = g_strdup_printf("Sign in to %s", lattice_homeserver_get_server_name(homeserver));
	gtk_label_set_text(GTK_LABEL(login->methods_title), title);
	gtk_widget_set_visible(login->password_group, lattice_homeserver_supports_password(homeserver));
	fill_idps(login, homeserver);
	gtk_widget_set_visible(login->oidc_button, lattice_homeserver_supports_oidc(homeserver));
	gtk_widget_set_visible(login->qr_button, lattice_homeserver_supports_qr_login(homeserver));
	any = lattice_homeserver_supports_password(homeserver) || lattice_homeserver_supports_sso(homeserver) ||
	      lattice_homeserver_supports_oidc(homeserver);
	gtk_widget_set_visible(login->none_label, !any);
	show_error(login->methods_error, NULL);
	adw_navigation_view_push_by_tag(login->nav, "methods");
	if (login->self->smoke && g_getenv("LATTICE_GUI_SMOKE_USER") != NULL &&
	    lattice_homeserver_supports_password(homeserver))
		on_password_sign_in(NULL, login);
}

/*
 * on_unlocked:
 *
 * The secret store is open (the keyring needs nothing; the passphrase
 * store asked through the accounts prompt), so every sign-in method on
 * the next page can keep what it gets: now probe the server.
 */
static void
on_unlocked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Login *login;
	g_autoptr(GError) error = NULL;

	login = user_data;
	if (!lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		if (login->dialog == NULL)
			return;
		set_busy(login, FALSE);
		/* the user closed the prompt: the page waits for Continue */
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
			return;
		show_error(login->server_error, error->message);
		return;
	}
	lattice_account_manager_probe_async(lattice_app_get_accounts(login->self->app),
	                                    gtk_editable_get_text(GTK_EDITABLE(login->server_entry)),
	                                    next_cancellable(login), on_probed, login);
}

static void
on_continue(
	GtkWidget *widget,
	gpointer   user_data
){
	Login *login;

	(void)widget;
	login = user_data;
	show_error(login->server_error, NULL);
	set_busy(login, TRUE);
	/* unlock first, as the terminal does: tokens and keys need the store */
	lattice_account_manager_unlock_async(lattice_app_get_accounts(login->self->app), next_cancellable(login),
	                                     on_unlocked, login);
}

/* ── building ────────────────────────────────────────────────────────── */

static GtkWidget *
wide_button(
	const gchar *label,
	gboolean     suggested
){
	GtkWidget *button;

	button = gtk_button_new_with_label(label);
	/* in two lines where one does not fit: a folded phone */
	gtk_label_set_wrap(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), TRUE);
	gtk_label_set_justify(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), GTK_JUSTIFY_CENTER);
	gtk_widget_add_css_class(button, "pill");
	if (suggested)
		gtk_widget_add_css_class(button, "suggested-action");
	gtk_widget_set_halign(button, GTK_ALIGN_CENTER);
	return button;
}

/* A page: header bar, then a clamped, scrollable column. */
static AdwNavigationPage *
page_new(
	const gchar *title,
	const gchar *tag,
	GtkWidget   *column
){
	GtkWidget *toolbar;
	GtkWidget *clamp;
	GtkWidget *scroller;

	toolbar = adw_toolbar_view_new();
	adw_toolbar_view_add_top_bar(ADW_TOOLBAR_VIEW(toolbar), adw_header_bar_new());
	gtk_widget_set_margin_top(column, 18);
	gtk_widget_set_margin_bottom(column, 24);
	gtk_widget_set_margin_start(column, 18);
	gtk_widget_set_margin_end(column, 18);
	clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(clamp), 420);
	adw_clamp_set_child(ADW_CLAMP(clamp), column);
	scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroller), clamp);
	adw_toolbar_view_set_content(ADW_TOOLBAR_VIEW(toolbar), scroller);
	return adw_navigation_page_new_with_tag(toolbar, title, tag);
}

static GtkWidget *
server_page(
	Login *login
){
	GtkWidget *column;
	GtkWidget *status;
	GtkWidget *list;
	GtkWidget *hint;
	GtkWidget *row;

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	status = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(status), "network-server-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(status), "Sign in to Matrix");
	adw_status_page_set_description(ADW_STATUS_PAGE(status),
	                                "Enter your homeserver: a server name, your Matrix ID or an address.");
	gtk_widget_add_css_class(status, "compact");
	gtk_box_append(GTK_BOX(column), status);

	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	login->server_entry = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(login->server_entry), "Homeserver");
	gtk_editable_set_text(GTK_EDITABLE(login->server_entry), "matrix.org");
	adw_entry_row_set_input_purpose(ADW_ENTRY_ROW(login->server_entry), GTK_INPUT_PURPOSE_URL);
	adw_entry_row_set_input_hints(ADW_ENTRY_ROW(login->server_entry), GTK_INPUT_HINT_NO_SPELLCHECK);
	g_signal_connect(login->server_entry, "entry-activated", G_CALLBACK(on_continue), login);
	gtk_list_box_append(GTK_LIST_BOX(list), login->server_entry);
	gtk_box_append(GTK_BOX(column), list);
	hint = gtk_label_new("For example matrix.org, @you:example.org or https://matrix.example.org");
	gtk_label_set_wrap(GTK_LABEL(hint), TRUE);
	gtk_label_set_xalign(GTK_LABEL(hint), 0.0f);
	gtk_widget_add_css_class(hint, "dim-label");
	gtk_widget_add_css_class(hint, "caption");
	gtk_box_append(GTK_BOX(column), hint);

	login->server_error = error_label();
	gtk_box_append(GTK_BOX(column), login->server_error);
	row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_set_halign(row, GTK_ALIGN_CENTER);
	login->server_spinner = adw_spinner_new();
	gtk_widget_set_visible(login->server_spinner, FALSE);
	gtk_box_append(GTK_BOX(row), login->server_spinner);
	login->server_button = wide_button("Continue", TRUE);
	g_signal_connect(login->server_button, "clicked", G_CALLBACK(on_continue), login);
	gtk_box_append(GTK_BOX(row), login->server_button);
	gtk_box_append(GTK_BOX(column), row);
	return column;
}

static GtkWidget *
methods_page(
	Login *login
){
	GtkWidget *column;
	GtkWidget *list;

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	login->methods_title = gtk_label_new(NULL);
	gtk_label_set_wrap(GTK_LABEL(login->methods_title), TRUE);
	gtk_widget_add_css_class(login->methods_title, "title-2");
	gtk_box_append(GTK_BOX(column), login->methods_title);

	/* the password form */
	login->password_group = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
	list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_NONE);
	gtk_widget_add_css_class(list, "boxed-list");
	login->user_entry = adw_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(login->user_entry), "User name or Matrix ID");
	adw_entry_row_set_input_hints(ADW_ENTRY_ROW(login->user_entry),
	                              GTK_INPUT_HINT_NO_SPELLCHECK | GTK_INPUT_HINT_LOWERCASE);
	gtk_list_box_append(GTK_LIST_BOX(list), login->user_entry);
	login->password_entry = adw_password_entry_row_new();
	adw_preferences_row_set_title(ADW_PREFERENCES_ROW(login->password_entry), "Password");
	g_signal_connect(login->password_entry, "entry-activated", G_CALLBACK(on_password_sign_in), login);
	gtk_list_box_append(GTK_LIST_BOX(list), login->password_entry);
	gtk_box_append(GTK_BOX(login->password_group), list);
	login->sign_in_button = wide_button("Sign in", TRUE);
	g_signal_connect(login->sign_in_button, "clicked", G_CALLBACK(on_password_sign_in), login);
	gtk_box_append(GTK_BOX(login->password_group), login->sign_in_button);
	gtk_box_append(GTK_BOX(column), login->password_group);

	/* the browser methods */
	login->sso_button = wide_button("Continue with single sign-on", FALSE);
	g_signal_connect(login->sso_button, "clicked", G_CALLBACK(on_browser_sign_in), login);
	gtk_box_append(GTK_BOX(column), login->sso_button);
	login->idp_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_set_visible(login->idp_box, FALSE);
	gtk_box_append(GTK_BOX(column), login->idp_box);
	login->oidc_button = wide_button("Continue with your account provider (OIDC)", FALSE);
	g_signal_connect(login->oidc_button, "clicked", G_CALLBACK(on_browser_sign_in), login);
	gtk_box_append(GTK_BOX(column), login->oidc_button);
	login->qr_button = wide_button("Sign in with a QR code from another device", FALSE);
	gtk_widget_set_visible(login->qr_button, FALSE);
	g_signal_connect(login->qr_button, "clicked", G_CALLBACK(on_qr_sign_in), login);
	gtk_box_append(GTK_BOX(column), login->qr_button);

	login->none_label = gtk_label_new("This homeserver offers no sign-in method lattice supports.");
	gtk_label_set_wrap(GTK_LABEL(login->none_label), TRUE);
	gtk_widget_set_visible(login->none_label, FALSE);
	gtk_box_append(GTK_BOX(column), login->none_label);
	login->methods_error = error_label();
	gtk_box_append(GTK_BOX(column), login->methods_error);
	return column;
}

static GtkWidget *
browser_page(
	Login *login
){
	GtkWidget *column;
	GtkWidget *status;
	GtkWidget *buttons;
	GtkWidget *button;

	column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
	status = adw_status_page_new();
	adw_status_page_set_icon_name(ADW_STATUS_PAGE(status), "web-browser-symbolic");
	adw_status_page_set_title(ADW_STATUS_PAGE(status), "Continue in your browser");
	adw_status_page_set_description(ADW_STATUS_PAGE(status),
	                                "Sign in on the page that opened. lattice is waiting for the browser to come "
	                                "back; if no page opened, open this address yourself:");
	gtk_widget_add_css_class(status, "compact");
	gtk_box_append(GTK_BOX(column), status);
	login->uri_label = gtk_label_new(NULL);
	gtk_label_set_selectable(GTK_LABEL(login->uri_label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(login->uri_label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(login->uri_label), PANGO_WRAP_CHAR);
	gtk_widget_add_css_class(login->uri_label, "monospace");
	gtk_box_append(GTK_BOX(column), login->uri_label);
	login->browser_error = error_label();
	gtk_box_append(GTK_BOX(column), login->browser_error);
	buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_set_halign(buttons, GTK_ALIGN_CENTER);
	button = wide_button("Open again", FALSE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_browser_reopen), login);
	gtk_box_append(GTK_BOX(buttons), button);
	button = wide_button("Cancel", FALSE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_browser_cancel), login);
	gtk_box_append(GTK_BOX(buttons), button);
	gtk_box_append(GTK_BOX(column), buttons);
	return column;
}

/*
 * lattice_gtk_login_autopilot:
 *
 * `make gui-smoke` only (LATTICE_GUI_SMOKE=1 under the headless display):
 * opens the dialog, types LATTICE_GUI_SMOKE_SERVER and continues; the
 * probe then signs in with LATTICE_GUI_SMOKE_USER and _PASSWORD, the
 * scripted mock homeserver's test user.  Never a real account.
 */
void
lattice_gtk_login_autopilot(
	LatticeGtkBackend *self
){
	Login *login;

	lattice_gtk_login_show(self);
	if (self->login == NULL || g_getenv("LATTICE_GUI_SMOKE_SERVER") == NULL)
		return;
	login = g_object_get_data(G_OBJECT(self->login), "lattice-login");
	gtk_editable_set_text(GTK_EDITABLE(login->server_entry), g_getenv("LATTICE_GUI_SMOKE_SERVER"));
	on_continue(NULL, login);
}

static gboolean
somebody_signed_in(
	LatticeApp *app
){
	LatticeAccount *active = lattice_app_get_active_account(app);

	return active != NULL && lattice_account_get_signed_in(active);
}

/*
 * on_somebody:
 *
 * The dialog is open because there was no account, and another client of
 * the daemon signed in: it goes, unless the user has begun to answer.  The
 * account may come first and be signed in a moment later.
 */
static void
on_somebody(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	AdwDialog *dialog = ADW_DIALOG(user_data);
	Login *login = g_object_get_data(G_OBJECT(dialog), "lattice-login");
	LatticeAccount *active;
	AdwNavigationPage *page;

	(void)pspec;
	if (login == NULL)
		return;
	active = lattice_app_get_active_account(login->self->app);
	if (active == NULL)
		return;
	if (!lattice_account_get_signed_in(active))
	{
		if (object != G_OBJECT(active))
			g_signal_connect_object(active, "notify::signed-in", G_CALLBACK(on_somebody), dialog, 0);
		return;
	}
	page = adw_navigation_view_get_visible_page(login->nav);
	if (page != NULL && g_strcmp0(adw_navigation_page_get_tag(page), "server") == 0 &&
	    g_strcmp0(gtk_editable_get_text(GTK_EDITABLE(login->server_entry)),
	              g_object_get_data(G_OBJECT(dialog), "lattice-server-text")) == 0 &&
	    gtk_widget_get_sensitive(login->server_entry))
		adw_dialog_force_close(dialog);
}

/*
 * lattice_gtk_login_show:
 *
 * Opens the sign-in dialog on its first page (one at a time).
 */
void
lattice_gtk_login_show(
	LatticeGtkBackend *self
){
	Login *login;

	if (self->login != NULL)
	{
		adw_dialog_present(self->login, self->window);
		return;
	}
	login = g_new0(Login, 1);
	login->self = self;
	login->cancellable = g_cancellable_new();
	login->dialog = adw_dialog_new();
	adw_dialog_set_title(login->dialog, "Sign in");
	adw_dialog_set_content_width(login->dialog, 480);
	adw_dialog_set_content_height(login->dialog, 560);
	login->nav = ADW_NAVIGATION_VIEW(adw_navigation_view_new());
	/* the first page added to an empty view becomes its root */
	adw_navigation_view_add(login->nav, page_new("Sign in", "server", server_page(login)));
	adw_navigation_view_add(login->nav, page_new("Sign-in method", "methods", methods_page(login)));
	adw_navigation_view_add(login->nav, page_new("Browser", "browser", browser_page(login)));
	adw_dialog_set_child(login->dialog, GTK_WIDGET(login->nav));
	g_object_set_data_full(G_OBJECT(login->dialog), "lattice-login", login, login_free);
	g_object_add_weak_pointer(G_OBJECT(login->dialog), (gpointer *)&login->dialog);
	self->login = login->dialog;
	g_object_add_weak_pointer(G_OBJECT(login->dialog), (gpointer *)&self->login);
	if (lattice_app_get_daemon_client(self->app) != NULL && !somebody_signed_in(self->app))
	{
		g_object_set_data_full(G_OBJECT(login->dialog), "lattice-server-text",
		                       g_strdup(gtk_editable_get_text(GTK_EDITABLE(login->server_entry))), g_free);
		g_signal_connect_object(lattice_app_get_accounts(self->app), "notify::active",
		                        G_CALLBACK(on_somebody), login->dialog, 0);
	}
	adw_dialog_present(login->dialog, self->window);
	gtk_widget_grab_focus(login->server_entry);
}

/**
 * lattice_gtk_login_again:
 * @self: the backend
 *
 * The sign-in dialog for a listed account that is signed out: its server
 * and its user are filled in.  Without such an account nothing opens.
 */
void
lattice_gtk_login_again(
	LatticeGtkBackend *self
){
	GListModel *accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	guint i;

	for (i = 0; i < g_list_model_get_n_items(accounts); i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		Login *login;

		if (lattice_account_get_signed_in(account) || lattice_account_get_user_id(account) == NULL ||
		    lattice_account_get_homeserver(account) == NULL)
			continue;
		lattice_gtk_login_show(self);
		login = g_object_get_data(G_OBJECT(self->login), "lattice-login");
		gtk_editable_set_text(GTK_EDITABLE(login->server_entry), lattice_account_get_homeserver(account));
		gtk_editable_set_text(GTK_EDITABLE(login->user_entry), lattice_account_get_user_id(account));
		return;
	}
}
