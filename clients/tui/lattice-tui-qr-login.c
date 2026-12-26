/* lattice-tui-qr-login.c - the terminal's sign in with QR and account settings overlays
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Two overlays over liblattice:
 *
 *   sign in with QR   one LatticeQrLogin (either side): s shows a code,
 *                     drawn as Unicode half blocks
 *                     (lattice_qr_login_render_text(): light modules as
 *                     blocks, so it scans on dark terminals too); f asks
 *                     for the path of an image of the other device's code
 *                     (decoded by liblattice, as for verification); then
 *                     the two-digit check code is typed here (this side
 *                     showed the code) or shown here (it scanned).  The
 *                     existing device shows the consent address to open.
 *                     Esc cancels.  Opened by L in Security & Privacy
 *                     ("Link a new device") and by the sign-in screen's
 *                     "QR code" method.
 *   account settings  email addresses (a add, c confirm after the mail,
 *                     x forget the pending one, d remove the selected),
 *                     P changes the password (typed twice, masked; o
 *                     toggles signing out the other sessions), D
 *                     deactivates behind the typed user id (e toggles
 *                     erasure).  Opened by M in Security & Privacy.
 *
 * Everything typed that is secret (passwords) is masked and wiped from
 * the line editor once handed to the library; the rendered code lines
 * are wiped (lattice_qr_login_free_text()).  Network text is drawn with
 * lattice_tui_draw_text(), which drops control characters.
 */

#include "lattice-tui-private.h"

#include <glib/gstdio.h>
#include <string.h>

#define QR_KEY      "lattice-tui-qr"
#define EDIT_MAX    (512)

typedef enum
{
	EDIT_NONE,
	EDIT_CODE,          /* the two digits */
	EDIT_PATH,          /* an image of the other device's code */
	EDIT_EMAIL,
	EDIT_PASSWORD,
	EDIT_PASSWORD_AGAIN,
	EDIT_DEACTIVATE
} EditKind;

/* The overlays' state, kept on the backend object. */
typedef struct
{
	LatticeTuiBackend *backend;     /* not a reference: we live on it */
	LatticeQrLogin    *login;
	gulong             notify_id;
	EditKind           edit;
	GString           *field;
	gchar             *password;    /* the first of the two (wiped) */
	gchar             *status;
	GListModel        *threepids;
	gint               sel;
	gboolean           sign_out_others;
	gboolean           erase;
} TuiQr;

static void
tui_qr_drop_login(
	TuiQr *qr
){
	if (qr->login == NULL)
		return;
	if (qr->notify_id != 0)
		g_signal_handler_disconnect(qr->login, qr->notify_id);
	qr->notify_id = 0;
	lattice_qr_login_cancel(qr->login);
	g_clear_object(&qr->login);
}

static void
tui_qr_free(
	gpointer data
){
	TuiQr *qr = data;

	tui_qr_drop_login(qr);
	lattice_tui_wipe_string(qr->field);
	g_string_free(qr->field, TRUE);
	if (qr->password != NULL)
		lattice_secret_free(qr->password);
	g_free(qr->status);
	g_clear_object(&qr->threepids);
	g_free(qr);
}

static TuiQr *
tui_qr(
	LatticeTuiBackend *self
){
	TuiQr *qr;

	qr = g_object_get_data(G_OBJECT(self), QR_KEY);
	if (qr == NULL)
	{
		qr = g_new0(TuiQr, 1);
		qr->backend = self;
		qr->field = g_string_new(NULL);
		qr->sign_out_others = TRUE;
		g_object_set_data_full(G_OBJECT(self), QR_KEY, qr, tui_qr_free);
	}
	return qr;
}

static void
set_status(
	TuiQr       *qr,
	const gchar *text
){
	g_free(qr->status);
	qr->status = g_strdup(text);
	lattice_tui_queue_redraw(qr->backend);
}

static void
start_edit(
	TuiQr    *qr,
	EditKind  kind
){
	lattice_tui_wipe_string(qr->field);
	qr->edit = kind;
	lattice_tui_queue_redraw(qr->backend);
}

static void
end_edit(
	TuiQr *qr
){
	lattice_tui_wipe_string(qr->field);
	qr->edit = EDIT_NONE;
}

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

/* ── sign in with QR ─────────────────────────────────────────────────── */

static void
on_qr_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

static void
on_qr_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	g_autoptr(GError) error = NULL;

	if (lattice_qr_login_finish(LATTICE_QR_LOGIN(source), result, &error))
	{
		lattice_tui_set_status(self, lattice_qr_login_get_is_new_device(LATTICE_QR_LOGIN(source))
		                       ? "Signed in with a QR code" : "The new device is signed in");
		if (lattice_qr_login_get_is_new_device(LATTICE_QR_LOGIN(source)) && self->overlay == TUI_OVERLAY_QR_LOGIN)
			lattice_tui_overlay_close(self);
	}
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

/* Shows @login (taken) in the overlay. */
static void
qr_open(
	LatticeTuiBackend *self,
	LatticeQrLogin    *login
){
	TuiQr *qr;

	qr = tui_qr(self);
	tui_qr_drop_login(qr);
	end_edit(qr);
	g_clear_pointer(&qr->status, g_free);
	qr->login = login;
	qr->notify_id = g_signal_connect(login, "notify", G_CALLBACK(on_qr_notify), self);
	lattice_tui_overlay_open(self, TUI_OVERLAY_QR_LOGIN);
}

/**
 * lattice_tui_link_device_open:
 * @self: the backend
 *
 * "Link a new device" for the active account (the demo shows its
 * stand-in code).
 */
void
lattice_tui_link_device_open(
	LatticeTuiBackend *self
){
	g_autoptr(GError) error = NULL;
	LatticeAccount *account;
	LatticeQrLogin *login;

	if (lattice_app_get_demo(self->app))
	{
		qr_open(self, lattice_qr_login_new_demo(FALSE));
		return;
	}
	account = lattice_app_get_active_account(self->app);
	login = (account != NULL) ? lattice_qr_login_new_link(account, &error) : NULL;
	if (login == NULL)
	{
		lattice_tui_set_status(self, error != NULL ? error->message : "Sign in first");
		return;
	}
	qr_open(self, login);
}

/**
 * lattice_tui_qr_sign_in_open:
 * @self: the backend
 * @base_url: the probed homeserver
 *
 * The sign-in screen's "QR code" method: this device signs in.
 */
void
lattice_tui_qr_sign_in_open(
	LatticeTuiBackend *self,
	const gchar       *base_url
){
	g_autoptr(GError) error = NULL;
	LatticeQrLogin *login;

	login = lattice_qr_login_new_sign_in(lattice_app_get_accounts(self->app), base_url, &error);
	if (login == NULL)
	{
		lattice_tui_set_status(self, error->message);
		return;
	}
	qr_open(self, login);
}

static void
qr_start(
	TuiQr  *qr,
	GBytes *scanned
){
	lattice_qr_login_start_async(qr->login, scanned, NULL, on_qr_done, g_object_ref(qr->backend));
}

/* the code was read (off the UI thread): sign in with it */
static void
on_qr_file_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeTuiBackend) backend = user_data;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;
	TuiQr *qr = tui_qr(backend);

	(void)source;
	payload = lattice_qr_decode_finish(result, &error);
	if (payload == NULL)
	{
		set_status(qr, error != NULL ? error->message : "No QR code was found");
		return;
	}
	qr_start(qr, payload);
}

/* Reads an image of the other device's code: checked (bounded before
 * reading), read and decoded on a worker thread by liblattice. */
static void
qr_scan_file(
	TuiQr       *qr,
	const gchar *typed
){
	g_autofree gchar *path = NULL;

	path = lattice_path_expand(g_strstrip(g_strdup(typed)));
	set_status(qr, "Reading the code\xe2\x80\xa6");
	lattice_qr_decode_file_async(path, NULL, on_qr_file_decoded, g_object_ref(qr->backend));
}

static void
draw_qr(
	LatticeTuiBackend *self,
	TuiQr             *qr
){
	LatticeQrLoginState state;
	g_autoptr(GBytes) modules = NULL;
	const gchar *status;
	guint width;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;

	w = 84;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, lattice_qr_login_get_is_new_device(qr->login)
	                                           ? "Sign in with a QR code" : "Link a new device");
	state = lattice_qr_login_get_state(qr->login);
	status = (qr->status != NULL) ? qr->status : lattice_qr_login_get_status_text(qr->login);
	if (status == NULL)
		status = lattice_qr_login_get_is_new_device(qr->login)
		         ? "s shows a code to scan with a signed-in device; f scans the code it shows"
		         : "s shows a code to scan with the new device; f scans the code it shows";
	lattice_tui_draw_text(y + 2, x + 2, w - 4, status, A_BOLD,
	                      state == LATTICE_QR_LOGIN_STATE_FAILED ? PAIR_WARNING : PAIR_POPUP);
	row = y + 4;

	/* the code, light modules as blocks */
	modules = lattice_qr_login_get_qr_modules(qr->login, &width);
	if (state == LATTICE_QR_LOGIN_STATE_SHOWING && modules != NULL)
	{
		gchar **lines = lattice_qr_login_render_text(modules, width);
		gint i;
		gint cols = (gint)width + 4;

		for (i = 0; lines != NULL && lines[i] != NULL && row < y + h - 4; i++)
			lattice_tui_draw_text(row++, x + MAX(2, (w - cols) / 2), cols, lines[i], A_NORMAL, PAIR_POPUP);
		if (lines != NULL && lines[i] != NULL)
			lattice_tui_draw_text(row++, x + 2, w - 4, "(the window is too small for the whole code)", A_NORMAL,
			                      PAIR_WARNING);
		lattice_qr_login_free_text(lines);
	}

	/* the check code */
	if (state == LATTICE_QR_LOGIN_STATE_SHOW_CODE ||
	    (lattice_qr_login_get_check_code(qr->login) != 0 && state == LATTICE_QR_LOGIN_STATE_WAITING &&
	     qr->edit == EDIT_NONE && lattice_qr_login_get_user_code(qr->login) == NULL))
	{
		g_autofree gchar *line = g_strdup_printf("Check code: %02u  (type it on the other device)",
		                                         lattice_qr_login_get_check_code(qr->login));

		lattice_tui_draw_text(row++, x + 2, w - 4, line, A_BOLD, PAIR_ACCENT);
	}
	if (lattice_qr_login_get_user_code(qr->login) != NULL)
	{
		g_autofree gchar *line = g_strdup_printf("The approval page should show the code %s",
		                                         lattice_qr_login_get_user_code(qr->login));

		lattice_tui_draw_text(row++, x + 2, w - 4, line, A_NORMAL, PAIR_POPUP);
	}
	if (lattice_qr_login_get_verification_uri(qr->login) != NULL)
	{
		lattice_tui_draw_text(row++, x + 2, w - 4, "Open this address to approve the new device:", A_NORMAL,
		                      PAIR_POPUP);
		lattice_tui_draw_text(row++, x + 4, w - 6, lattice_qr_login_get_verification_uri(qr->login), A_UNDERLINE,
		                      PAIR_LINK);
	}

	/* the editor; then the keys */
	if (state == LATTICE_QR_LOGIN_STATE_CONFIRM_CODE && qr->edit == EDIT_NONE)
		start_edit(qr, EDIT_CODE);
	if (qr->edit == EDIT_CODE || qr->edit == EDIT_PATH)
	{
		g_autofree gchar *shown = g_strconcat(qr->field->str, "_", NULL);

		lattice_tui_draw_text(y + h - 3, x + 2, 34, qr->edit == EDIT_CODE ? "Digits the other device shows:"
		                                                                  : "Image of their code:", A_BOLD,
		                      PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 36, 1, w - 38, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 37, w - 40, shown, A_NORMAL, PAIR_COMPOSER);
	}
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, state == LATTICE_QR_LOGIN_STATE_IDLE
	                      ? "s show a code \xc2\xb7 f scan theirs from an image file \xc2\xb7 Esc close"
	                      : qr->edit != EDIT_NONE ? "Enter confirm \xc2\xb7 Esc cancel"
	                      : "Esc cancel / close", A_NORMAL, PAIR_POPUP_DIM);
}

static gboolean
qr_key(
	LatticeTuiBackend *self,
	TuiQr             *qr,
	wint_t             ch,
	gboolean           function_key
){
	LatticeQrLoginState state;

	state = lattice_qr_login_get_state(qr->login);
	if (qr->edit != EDIT_NONE)
	{
		if (!function_key && ch == 27)
		{
			end_edit(qr);
			if (state == LATTICE_QR_LOGIN_STATE_CONFIRM_CODE)
				lattice_qr_login_cancel(qr->login);
			return TRUE;
		}
		if (!is_enter(ch, function_key))
		{
			lattice_tui_field_key(qr->field, ch, function_key, qr->edit == EDIT_CODE ? 2 : EDIT_MAX);
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
		if (qr->edit == EDIT_CODE)
		{
			g_autoptr(GError) error = NULL;
			gchar *end = NULL;
			guint64 code = g_ascii_strtoull(qr->field->str, &end, 10);

			if (qr->field->len == 0 || end == NULL || *end != '\0' || code > 99)
			{
				set_status(qr, "Type the two digits the other device shows");
				return TRUE;
			}
			if (!lattice_qr_login_confirm_check_code(qr->login, (guint)code, &error))
				set_status(qr, error->message);
		}
		else if (qr->edit == EDIT_PATH)
		{
			g_autofree gchar *path = g_strdup(qr->field->str);

			end_edit(qr);
			qr_scan_file(qr, path);
			return TRUE;
		}
		end_edit(qr);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (function_key)
		return TRUE;
	switch (ch)
	{
	case 27:
	case 'q':
		tui_qr_drop_login(qr);
		lattice_tui_overlay_close(self);
		break;
	case 's':
		if (state == LATTICE_QR_LOGIN_STATE_IDLE)
			qr_start(qr, NULL);
		break;
	case 'f':
		if (state == LATTICE_QR_LOGIN_STATE_IDLE && lattice_qr_can_decode())
			start_edit(qr, EDIT_PATH);
		break;
	default:
		break;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* ── account settings ────────────────────────────────────────────────── */

static void
on_3pids(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	TuiQr *qr = tui_qr(self);
	g_autoptr(GError) error = NULL;
	GListModel *list;

	list = lattice_account_list_3pids_finish(LATTICE_ACCOUNT(source), result, &error);
	if (list == NULL)
		set_status(qr, error->message);
	g_clear_object(&qr->threepids);
	qr->threepids = list;
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
reload_3pids(
	LatticeTuiBackend *self
){
	LatticeAccount *account = lattice_app_get_active_account(self->app);

	if (account != NULL)
		lattice_account_list_3pids_async(account, NULL, on_3pids, g_object_ref(self));
}

static void
on_admin(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	TuiQr *qr = tui_qr(self);
	g_autoptr(GError) error = NULL;
	const gchar *done;

	done = g_object_get_data(G_OBJECT(self), "lattice-tui-admin-done");
	if (!lattice_account_admin_finish(LATTICE_ACCOUNT(source), result, &error))
		set_status(qr, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? "Cancelled" : error->message);
	else
		set_status(qr, done);
	if (lattice_account_get_signed_in(LATTICE_ACCOUNT(source)))
		reload_3pids(self);
	g_object_unref(self);
}

static void
admin_run(
	LatticeTuiBackend *self,
	const gchar       *done
){
	g_object_set_data_full(G_OBJECT(self), "lattice-tui-admin-done", g_strdup(done), g_free);
}

/**
 * lattice_tui_account_admin_open:
 * @self: the backend
 *
 * Account settings for the active account.
 */
void
lattice_tui_account_admin_open(
	LatticeTuiBackend *self
){
	LatticeAccount *account;
	TuiQr *qr;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL || !lattice_account_get_signed_in(account))
	{
		lattice_tui_set_status(self, "Sign in to change account settings");
		return;
	}
	qr = tui_qr(self);
	end_edit(qr);
	g_clear_pointer(&qr->status, g_free);
	qr->sel = 0;
	lattice_tui_overlay_open(self, TUI_OVERLAY_ACCOUNT_ADMIN);
	reload_3pids(self);
}

static void
draw_admin(
	LatticeTuiBackend *self,
	TuiQr             *qr
){
	LatticeAccount *account;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	guint n;
	guint i;

	w = 90;
	h = MIN(self->rows - 2, 24);
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Account settings");
	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
		return;
	lattice_tui_draw_text(y + 2, x + 2, w - 4, lattice_account_get_user_id(account), A_BOLD, PAIR_POPUP);
	row = y + 4;
	lattice_tui_draw_text(row++, x + 2, w - 4, "Email addresses", A_BOLD | A_UNDERLINE, PAIR_POPUP);
	n = (qr->threepids != NULL) ? g_list_model_get_n_items(qr->threepids) : 0;
	qr->sel = CLAMP(qr->sel, 0, MAX(0, (gint)n - 1));
	if (n == 0)
		lattice_tui_draw_text(row++, x + 4, w - 6, qr->threepids == NULL ? "loading\xe2\x80\xa6" : "none", A_NORMAL,
		                      PAIR_POPUP_DIM);
	for (i = 0; i < n && row < y + h - 8; i++)
	{
		g_autoptr(LatticeThirdPartyId) id = g_list_model_get_item(qr->threepids, i);
		g_autofree gchar *line = g_strdup_printf("%s %s", (gint)i == qr->sel ? "\xe2\x96\xb6" : " ",
		                                         lattice_third_party_id_get_address(id));

		lattice_tui_fill(row, x + 1, 1, w - 2, (gint)i == qr->sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		lattice_tui_draw_text(row++, x + 3, w - 6, line, A_NORMAL, (gint)i == qr->sel ? PAIR_POPUP_SEL : PAIR_POPUP);
	}
	if (lattice_account_get_email_pending(account))
		lattice_tui_draw_text(row++, x + 4, w - 6, "A link was mailed: open it, then c confirms (x forgets it)",
		                      A_NORMAL, PAIR_ACCENT);
	row++;
	{
		g_autofree gchar *line = g_strdup_printf("Password: P changes it (sign out other sessions: %s, o toggles)",
		                                         qr->sign_out_others ? "yes" : "no");

		lattice_tui_draw_text(row++, x + 2, w - 4, line, A_NORMAL, PAIR_POPUP);
	}
	{
		g_autofree gchar *line = g_strdup_printf("Deactivate: D, permanent (erase messages too: %s, e toggles)",
		                                         qr->erase ? "yes" : "no");

		lattice_tui_draw_text(row++, x + 2, w - 4, line, A_NORMAL, PAIR_WARNING);
	}

	if (qr->edit != EDIT_NONE)
	{
		g_autoptr(GString) shown = g_string_new(NULL);
		const gchar *label;
		gboolean masked;
		glong k;

		masked = (qr->edit == EDIT_PASSWORD || qr->edit == EDIT_PASSWORD_AGAIN);
		label = qr->edit == EDIT_EMAIL ? "Email address:"
		        : qr->edit == EDIT_PASSWORD ? "New password:"
		        : qr->edit == EDIT_PASSWORD_AGAIN ? "New password again:" : "Type your user id to confirm:";
		if (masked)
			for (k = 0; k < g_utf8_strlen(qr->field->str, -1); k++)
				g_string_append(shown, "\xe2\x80\xa2");
		else
			g_string_assign(shown, qr->field->str);
		g_string_append_c(shown, '_');
		lattice_tui_draw_text(y + h - 3, x + 2, 32, label, A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 34, 1, w - 36, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 35, w - 38, shown->str, A_NORMAL, PAIR_COMPOSER);
	}
	else if (qr->status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, qr->status, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, qr->edit != EDIT_NONE ? "Enter confirm \xc2\xb7 Esc cancel"
	                      : "j/k \xc2\xb7 a add email \xc2\xb7 c confirm \xc2\xb7 d remove \xc2\xb7 P password "
	                        "\xc2\xb7 D deactivate \xc2\xb7 Esc", A_NORMAL, PAIR_POPUP_DIM);
}

static gboolean
admin_key(
	LatticeTuiBackend *self,
	TuiQr             *qr,
	wint_t             ch,
	gboolean           function_key
){
	LatticeAccount *account;

	account = lattice_app_get_active_account(self->app);
	if (account == NULL)
	{
		lattice_tui_overlay_close(self);
		return TRUE;
	}
	if (qr->edit != EDIT_NONE)
	{
		if (!function_key && ch == 27)
		{
			end_edit(qr);
			if (qr->password != NULL)
				lattice_secret_free(g_steal_pointer(&qr->password));
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
		if (!is_enter(ch, function_key))
		{
			lattice_tui_field_key(qr->field, ch, function_key, EDIT_MAX);
			lattice_tui_queue_redraw(self);
			return TRUE;
		}
		switch (qr->edit)
		{
		case EDIT_EMAIL:
			admin_run(self, "Mail sent: open the link, then press c");
			lattice_account_request_email_async(account, qr->field->str, NULL, on_admin, g_object_ref(self));
			end_edit(qr);
			break;
		case EDIT_PASSWORD:
			if (qr->password != NULL)
				lattice_secret_free(qr->password);
			qr->password = g_strdup(qr->field->str);
			start_edit(qr, EDIT_PASSWORD_AGAIN);
			break;
		case EDIT_PASSWORD_AGAIN:
			if (g_strcmp0(qr->password, qr->field->str) != 0)
				set_status(qr, "The two passwords differ");
			else
			{
				admin_run(self, "Password changed");
				lattice_account_change_password_async(account, qr->password, qr->sign_out_others, NULL, on_admin,
				                                      g_object_ref(self));
			}
			if (qr->password != NULL)
				lattice_secret_free(g_steal_pointer(&qr->password));
			end_edit(qr);
			break;
		case EDIT_DEACTIVATE:
			/* the library refuses anything but the exact user id */
			if (!lattice_account_deactivation_confirmed(account, qr->field->str))
				set_status(qr, "That is not your user id; nothing was done");
			else
			{
				admin_run(self, "The account was deactivated and signed out");
				lattice_account_deactivate_async(account, qr->field->str, qr->erase, NULL, on_admin,
				                                 g_object_ref(self));
			}
			end_edit(qr);
			break;
		case EDIT_CODE:
		case EDIT_PATH:
		case EDIT_NONE:
		default:
			end_edit(qr);
			break;
		}
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	if (function_key)
	{
		if (ch == KEY_DOWN)
			qr->sel++;
		else if (ch == KEY_UP)
			qr->sel = MAX(0, qr->sel - 1);
		lattice_tui_queue_redraw(self);
		return TRUE;
	}
	switch (ch)
	{
	case 27:
	case 'q':
		lattice_tui_overlay_close(self);
		break;
	case 'j':
		qr->sel++;
		break;
	case 'k':
		qr->sel = MAX(0, qr->sel - 1);
		break;
	case 'a':
		start_edit(qr, EDIT_EMAIL);
		break;
	case 'c':
		admin_run(self, "Address added");
		lattice_account_confirm_email_async(account, NULL, on_admin, g_object_ref(self));
		break;
	case 'x':
		lattice_account_cancel_email(account);
		break;
	case 'd':
		if (qr->threepids != NULL && qr->sel < (gint)g_list_model_get_n_items(qr->threepids))
		{
			g_autoptr(LatticeThirdPartyId) id = g_list_model_get_item(qr->threepids, (guint)qr->sel);

			admin_run(self, "Address removed");
			lattice_account_remove_3pid_async(account, lattice_third_party_id_get_medium(id),
			                                  lattice_third_party_id_get_address(id), NULL, on_admin,
			                                  g_object_ref(self));
		}
		break;
	case 'P':
		start_edit(qr, EDIT_PASSWORD);
		break;
	case 'o':
		qr->sign_out_others = !qr->sign_out_others;
		break;
	case 'D':
		start_edit(qr, EDIT_DEACTIVATE);
		break;
	case 'e':
		qr->erase = !qr->erase;
		break;
	default:
		break;
	}
	lattice_tui_queue_redraw(self);
	return TRUE;
}

/* ── dispatch ────────────────────────────────────────────────────────── */

/**
 * lattice_tui_qr_login_draw:
 * @self: the backend
 *
 * Draws the sign-in-with-QR or the account settings overlay.
 */
void
lattice_tui_qr_login_draw(
	LatticeTuiBackend *self
){
	TuiQr *qr = tui_qr(self);

	if (self->overlay == TUI_OVERLAY_QR_LOGIN && qr->login != NULL)
		draw_qr(self, qr);
	else if (self->overlay == TUI_OVERLAY_ACCOUNT_ADMIN)
		draw_admin(self, qr);
}

/**
 * lattice_tui_qr_login_editing:
 * @self: the backend
 *
 * Returns: whether one of the two overlays has a line of text open
 */
gboolean
lattice_tui_qr_login_editing(
	LatticeTuiBackend *self
){
	return tui_qr(self)->edit != EDIT_NONE;
}

/**
 * lattice_tui_qr_login_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * Returns: %TRUE (the overlay has every key)
 */
gboolean
lattice_tui_qr_login_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	TuiQr *qr = tui_qr(self);

	if (self->overlay == TUI_OVERLAY_QR_LOGIN)
	{
		if (qr->login == NULL)
		{
			lattice_tui_overlay_close(self);
			return TRUE;
		}
		return qr_key(self, qr, ch, function_key);
	}
	return admin_key(self, qr, ch, function_key);
}
