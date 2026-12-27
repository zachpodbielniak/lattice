/* lattice-lrg-security.c - verification, recovery, key backup, sessions
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Forms over liblattice's LatticeSecurityCenter, LatticeVerificationSession
 * and LatticeQrLogin.  Every decision and every sentence about a state is
 * the library's; a row never claims more than it verified.
 *
 * Secrets: a recovery key or passphrase is typed masked and handed over by
 * the form's own way for secrets.  The new recovery key is shown once: it
 * is drawn letter by letter from the one copy there is, so that no text
 * cache keeps it, and wiped when the user says it was saved.  The lock
 * hides it and it comes back after.  The squares of a QR code are drawn
 * from the library's bytes and saved nowhere.
 *
 * A request to verify opens by itself, unless something is in the way (a
 * page, a form, a message half written): then a line says so, and it opens
 * as soon as nothing is.  For half a second it takes no key, which may have
 * been meant for what was there before.
 */

#include "lattice-lrg-private.h"

#include <math.h>
#include <raylib.h>
#include <string.h>

/* How long a request that opened by itself takes no answer */
#define GRACE_US (G_USEC_PER_SEC / 2)

static LatticeLrgFormRow *
button(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *title,
	const gchar    *detail,
	const gchar    *label
){
	LatticeLrgFormRow *row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_BUTTON, NULL, id, title, detail);

	row->value = g_strdup(label);
	return row;
}

static void
heading(
	LatticeLrgForm *form,
	const gchar    *title,
	const gchar    *detail
){
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_HEADING, NULL, NULL, title, detail);
}

/* An operation of the center ended: what came of it. */
static void
on_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	LatticeSecurityCenter *center = LATTICE_SECURITY_CENTER(source);
	g_autoptr(GError) error = NULL;
	gboolean ok = lattice_security_center_finish(center, result, &error);

	/* a restore that was stopped: the library's line says what was kept */
	if (ok || (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
	           lattice_security_center_get_status_text(center) != NULL))
		lattice_lrg_form_say(form, lattice_security_center_get_status_text(center));
	else
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

/* ── a QR code ────────────────────────────────────────────────────────── */

/* Dark squares on white with a quiet zone, whatever the theme: a camera has
 * to read it. */
static void
paint_qr(
	LrgPaintList *list,
	GBytes       *modules,
	guint         n,
	gfloat        x,
	gfloat        y,
	gfloat        side
){
	const guint8 *m = g_bytes_get_data(modules, NULL);
	GrlColor white = { 255, 255, 255, 255 };
	GrlColor black = { 0, 0, 0, 255 };
	gfloat cell;
	guint row;
	guint column;

	if (n == 0 || g_bytes_get_size(modules) < (gsize)n * n)
		return;
	cell = floorf(side / (gfloat)(n + 8));
	side = cell * (gfloat)(n + 8);
	lrg_paint_list_rect(list, x, y, side, side, 10.0f, &white);
	for (row = 0; row < n; row++)
	{
		for (column = 0; column < n; column++)
		{
			guint run = 0;

			/* neighbours in one piece: no hairlines between them */
			while (column + run < n && m[row * n + column + run] != 0)
				run++;
			if (run == 0)
				continue;
			lrg_paint_list_rect(list, x + cell * (gfloat)(column + 4), y + cell * (gfloat)(row + 4), cell * (gfloat)run,
			                    cell + 0.5f, 0.0f, &black);
			column += run;
		}
	}
}

/* ── verifying ────────────────────────────────────────────────────────── */

typedef struct
{
	LatticeVerificationSession *session;
	gulong                      notify_id;
	gboolean                    numbers;    /* instead of emoji */
	gint64                      since;      /* when it opened by itself or changed, else 0 */
	GBytes                     *qr;
	guint                       qr_width;
} Verify;

static void
verify_free(
	gpointer data
){
	Verify *v = data;

	g_clear_signal_handler(&v->notify_id, v->session);
	g_clear_pointer(&v->qr, g_bytes_unref);
	g_object_unref(v->session);
	g_free(v);
}

static void
verify_fill(
	LatticeLrgForm *form
){
	Verify *v = form->data;
	g_autofree gchar *status = lattice_verification_session_dup_status_text(v->session);
	LatticeVerificationState state = lattice_verification_session_get_state(v->session);
	LatticeLrgFormRow *row;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, status, NULL);
	g_clear_pointer(&v->qr, g_bytes_unref);
	switch (state)
	{
	case LATTICE_VERIFICATION_STATE_REQUESTED:
		if (lattice_verification_session_get_incoming(v->session))
		{
			(void)button(form, "accept", "Accept", "Go on and compare.", "Accept");
			(void)button(form, "cancel", "Decline", NULL, "Decline");
			return;
		}
		break;
	case LATTICE_VERIFICATION_STATE_READY:
		if (lattice_verification_session_can_show_qr(v->session))
			v->qr = lattice_verification_session_get_qr_modules(v->session, &v->qr_width, NULL);
		if (v->qr != NULL)
		{
			row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "qr", NULL, NULL);
			row->height = 300.0;
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
			                           "Scan this code with your other session, or compare emoji.", NULL);
		}
		(void)button(form, "sas", "Compare emoji", "Both screens show seven; you say whether they are the same.", "Compare");
		if (lattice_verification_session_can_scan_qr(v->session) && lattice_qr_can_decode())
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "scan", "Scan its code from a picture",
			                           "The path of a photo or a screenshot of the other session's code.");
		if (lattice_verification_session_can_scan_qr(v->session) && lattice_qr_can_decode())
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "choose:scan", "Choose the picture\xe2\x80\xa6", NULL);
		if (lattice_verification_session_can_scan_qr(v->session) && lattice_lrg_scan_is_available())
			(void)button(form, "camera", "Scan its code with the camera", "It opens now, and closes with the first code.", "Scan");
		break;
	case LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED:
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "sas", NULL, NULL);
		row->height = v->numbers ? 80.0 : 130.0;
		(void)button(form, "match", "They match", "The other screen shows the same, in the same order.", "They match");
		row = button(form, "mismatch", "They don't match", "Somebody may be between you: nothing is trusted.", "They don't");
		row->danger = TRUE;
		(void)button(form, "numbers", v->numbers ? "Compare emoji instead" : "Compare numbers instead", NULL,
		             v->numbers ? "Emoji" : "Numbers");
		break;
	case LATTICE_VERIFICATION_STATE_RECIPROCATED:
		(void)button(form, "scanned", "The other session scanned the code", "Its screen says that it worked.", "Yes, it did");
		row = button(form, "cancel", "It did not", NULL, "No");
		row->danger = TRUE;
		return;
	case LATTICE_VERIFICATION_STATE_DONE:
	case LATTICE_VERIFICATION_STATE_CANCELLED:
		(void)button(form, "close", "Done", NULL, "Close");
		return;
	default:
		break;
	}
	(void)button(form, "cancel", "Stop verifying", NULL, "Cancel");
}

static void
on_scan_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	Verify *v = form->data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) payload = lattice_qr_decode_finish(result, &error);

	(void)source;
	if (payload != NULL && !form->closed && !lattice_verification_session_scan_qr(v->session, payload, &error))
		lattice_lrg_form_say(form, error->message);
	else if (payload == NULL)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_unref(form);
}

static void
on_session_scanned(
	LatticeLrgForm *form,
	GBytes         *payload
){
	g_autoptr(GError) error = NULL;

	if (!lattice_verification_session_scan_qr(((Verify *)form->data)->session, payload, &error))
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static void
verify_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	g_autofree gchar *path = NULL;

	if (strcmp(id, "scan") != 0 || *value == '\0')
		return;
	path = lattice_path_expand(value);
	lattice_lrg_form_say(form, "Looking for a code\xe2\x80\xa6");
	lattice_qr_decode_file_async(path, NULL, on_scan_read, lattice_lrg_form_ref(form));
}

static void
verify_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Verify *v = form->data;
	g_autoptr(GError) error = NULL;
	gboolean ok = TRUE;

	/* it opened under the user's hands */
	if (v->since != 0 && g_get_monotonic_time() - v->since < GRACE_US)
		return;
	if (strcmp(id, "accept") == 0)
		ok = lattice_verification_session_accept(v->session, &error);
	else if (strcmp(id, "sas") == 0)
		ok = lattice_verification_session_start_sas(v->session, &error);
	else if (strcmp(id, "match") == 0)
		ok = lattice_verification_session_confirm(v->session, &error);
	else if (strcmp(id, "scanned") == 0)
		ok = lattice_verification_session_confirm_reciprocation(v->session, &error);
	else if (strcmp(id, "camera") == 0)
	{
		lattice_lrg_open_scan(form, NULL, on_session_scanned);
		return;
	}
	else if (strcmp(id, "mismatch") == 0)
		lattice_verification_session_mismatch(v->session);
	else if (strcmp(id, "numbers") == 0)
		v->numbers = !v->numbers;
	else
	{
		/* closed() cancels what is not finished */
		lattice_lrg_close_form(form);
		return;
	}
	if (!ok)
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
}

static void
verify_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	Verify *v = form->data;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor bg = lattice_lrg_color(self->palette.highlight, 0.10);
	guint a = 0;
	guint b = 0;
	guint c = 0;
	guint i;

	if (strcmp(id, "qr") == 0)
	{
		if (v->qr != NULL)
			paint_qr(list, v->qr, v->qr_width, x + (width - 290.0f) * 0.5f, y + 4.0f, 290.0f);
		return;
	}
	if (v->numbers && lattice_verification_session_get_decimals(v->session, &a, &b, &c))
	{
		g_autofree gchar *text = g_strdup_printf("%u   %u   %u", a, b, c);
		gfloat w = lattice_lrg_label_width(self, text, 28.0f, LRG_FACE_BOLD);

		lattice_lrg_paint_label(self, list, text, x + (width - w) * 0.5f, y + 20.0f, 0.0f, 28.0f, LRG_FACE_BOLD, &fg);
		return;
	}
	{
		g_auto(GStrv) emoji = lattice_verification_session_get_emoji(v->session);
		g_auto(GStrv) names = lattice_verification_session_get_emoji_names(v->session);
		gfloat cell = width / 7.0f;

		for (i = 0; emoji != NULL && names != NULL && emoji[i] != NULL && names[i] != NULL && i < 7; i++)
		{
			gfloat left = x + cell * (gfloat)i;
			gfloat w = lattice_lrg_label_width(self, emoji[i], 40.0f, LRG_FACE_REGULAR);
			gfloat n = MIN(cell - 6.0f, lattice_lrg_label_width(self, names[i], 12.5f, LRG_FACE_BOLD));

			lrg_paint_list_rect(list, left + 3.0f, y + 6.0f, cell - 6.0f, 112.0f, 12.0f, &bg);
			lattice_lrg_paint_label(self, list, emoji[i], left + (cell - w) * 0.5f, y + 22.0f, 0.0f, 40.0f, LRG_FACE_REGULAR, &fg);
			lattice_lrg_paint_label(self, list, names[i], left + (cell - n) * 0.5f, y + 88.0f, cell - 6.0f, 12.5f, LRG_FACE_BOLD,
			                        &fg);
		}
	}
}

static void
verify_closed(
	LatticeLrgForm *form
){
	Verify *v = form->data;

	g_clear_signal_handler(&v->notify_id, v->session);
	if (!lattice_verification_session_is_finished(v->session))
		lattice_verification_session_cancel(v->session);
}

static const LatticeLrgFormFuncs verify_funcs = {
	.name = "verify", .fill = verify_fill, .set = verify_set, .act = verify_act, .closed = verify_closed, .draw = verify_draw
};

static void
on_verify_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeLrgForm *form = user_data;

	(void)object;
	(void)pspec;
	/* other buttons than a moment ago: a press on its way is not for them */
	((Verify *)form->data)->since = g_get_monotonic_time();
	lattice_lrg_form_update(form);
}

static void
open_verification(
	LatticeLrgBackend          *self,
	LatticeVerificationSession *session,
	gboolean                    by_itself
){
	Verify *v = g_new0(Verify, 1);
	LatticeLrgForm *form;

	v->session = g_object_ref(session);
	v->since = by_itself ? g_get_monotonic_time() : 0;
	form = lattice_lrg_open_form(self, &verify_funcs, lattice_verification_session_get_title(session), v, verify_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	v->notify_id = g_signal_connect(session, "notify::state", G_CALLBACK(on_verify_state), form);
	lattice_lrg_shell_relayout(self);
}

void
lattice_lrg_open_verification(
	LatticeLrgBackend          *self,
	LatticeVerificationSession *session
){
	open_verification(self, session, FALSE);
}

/* ── somebody's sessions, as they become known ────────────────────────── */

/* A page about the sessions of somebody.  A client of the daemon has none of
 * them when it opens, and what it blocks or verifies is so once the daemon
 * says it: the page follows LatticeSecurityCenter::devices-changed. */
typedef struct
{
	LatticeLrgForm        *form;       /* the owner; not counted */
	LatticeSecurityCenter *center;     /* or NULL */
	gchar                 *user_id;
	gulong                 devices_id;
} Watch;

static void
on_devices_changed(
	LatticeSecurityCenter *center,
	const gchar           *user_id,
	gpointer               user_data
){
	Watch *watch = user_data;

	(void)center;
	if (user_id == NULL || g_strcmp0(user_id, watch->user_id) == 0)
		lattice_lrg_form_update(watch->form);
}

static void
watch_devices(
	Watch                 *watch,
	LatticeLrgForm        *form,
	LatticeSecurityCenter *center,
	const gchar           *user_id
){
	watch->form = form;
	watch->center = g_object_ref(center);
	watch->user_id = g_strdup(user_id);
	watch->devices_id = g_signal_connect(center, "devices-changed", G_CALLBACK(on_devices_changed), watch);
}

/* When the page closes; its data may live on with an answer that is due. */
static void
unwatch_devices(
	Watch *watch
){
	if (watch->center != NULL)
		g_clear_signal_handler(&watch->devices_id, watch->center);
	g_clear_object(&watch->center);
	g_clear_pointer(&watch->user_id, g_free);
}

/* ── one session (a device) ───────────────────────────────────────────── */

typedef struct
{
	gchar *user_id;
	gchar *device_id;
	Watch  watch;
} DeviceData;

static void
device_data_free(
	gpointer data
){
	DeviceData *d = data;

	unwatch_devices(&d->watch);
	g_free(d->user_id);
	g_free(d->device_id);
	g_free(d);
}

static LatticeDevice *
find_device(
	LatticeLrgBackend *self,
	DeviceData        *d
){
	GListModel *all = self->security != NULL ? lattice_security_center_get_devices(self->security, d->user_id) : NULL;
	guint i;

	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(all, i);

		if (g_strcmp0(lattice_device_get_device_id(device), d->device_id) == 0)
			return g_steal_pointer(&device);
	}
	return NULL;
}

static gboolean
is_own(
	LatticeLrgBackend *self,
	const gchar       *user_id
){
	return g_strcmp0(user_id, lattice_security_center_get_user_id(self->security)) == 0;
}

/* The fingerprint in groups of four, as it is read aloud. */
static gchar *
grouped(
	const gchar *text
){
	GString *out = g_string_new(NULL);
	guint i;

	/* it may come in groups already */
	if (text != NULL && strchr(text, ' ') != NULL)
		return g_string_free(g_string_assign(out, text), FALSE);
	for (i = 0; text != NULL && text[i] != '\0'; i++)
	{
		if (i > 0 && i % 4 == 0)
			g_string_append_c(out, ' ');
		g_string_append_c(out, text[i]);
	}
	return g_string_free(out, FALSE);
}

static void
device_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	DeviceData *d = form->data;
	g_autoptr(LatticeDevice) device = find_device(self, d);
	g_autofree gchar *print = NULL;
	g_autofree gchar *line = NULL;
	gboolean own;
	LatticeLrgFormRow *row;

	if (device == NULL)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "This session is gone.", NULL);
		return;
	}
	own = is_own(self, d->user_id);
	print = grouped(lattice_device_get_fingerprint(device));
	line = g_strdup_printf("%s\nSession %s\nFingerprint %s",
	                       lattice_device_get_is_current(device) ? "This is the session you are using."
	                       : lattice_device_get_verified(device) ? "Verified."
	                       : lattice_device_get_locally_verified(device) ? "Verified by its fingerprint, on this session only."
	                       : lattice_device_get_blocked(device) ? "Blocked: it is never given a key."
	                       : !lattice_device_get_has_keys(device) ? "It does not support encryption." : "Not verified.",
	                       lattice_device_get_device_id(device), *print != '\0' ? print : "(none)");
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, line, NULL);
	if (!lattice_device_get_is_current(device) && lattice_device_get_has_keys(device))
	{
		if (!lattice_device_get_verified(device))
		{
			(void)button(form, "verify", "Verify", "Compare emoji with it, or scan a code.", "Verify");
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "fingerprint", "Verify by fingerprint",
			                           "Type or paste what its own security page shows. Only an exact match counts, and only on "
			                           "this session.");
		}
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "block", "Block",
		                           "Never share keys with it: it cannot read what is sent from now on.");
		row->value = g_strdup(lattice_device_get_blocked(device) ? "true" : "false");
	}
	if (own)
	{
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "name", "Name",
		                           "Other people in your encrypted rooms can see it.");
		row->value = g_strdup(lattice_device_get_display_name(device));
		if (!lattice_device_get_is_current(device))
		{
			row = button(form, "signout", "Sign it out", "It loses access to your account and your encrypted messages.",
			             "Sign out");
			row->danger = TRUE;
		}
	}
}

static void
device_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeLrgBackend *self = form->self;
	DeviceData *d = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "name") == 0)
		lattice_security_center_rename_device_async(self->security, d->device_id, value, NULL, on_done,
		                                            lattice_lrg_form_ref(form));
	else if (strcmp(id, "block") == 0)
	{
		if (!lattice_security_center_block_device(self->security, d->user_id, d->device_id, strcmp(value, "true") == 0, &error))
			lattice_lrg_form_say(form, error->message);
	}
	else if (strcmp(id, "fingerprint") == 0 && *value != '\0')
		lattice_lrg_form_say(form, lattice_security_center_verify_device_manually(self->security, d->user_id, d->device_id, value,
		                                                                          &error)
		                     ? "Verified on this session" : error->message);
	lattice_lrg_form_update(form);
}

static void
on_sign_out(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;

	(void)yes;
	/* the server may want the password: the account's prompt asks */
	if (self->security != NULL && !form->closed)
		lattice_security_center_delete_device_async(self->security, ((DeviceData *)form->data)->device_id, NULL, on_done,
		                                            lattice_lrg_form_ref(form));
	lattice_lrg_form_unref(form);
}

static void
device_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	DeviceData *d = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "verify") == 0)
	{
		g_autoptr(LatticeVerificationSession) session = lattice_security_center_verify_device(self->security, d->user_id,
		                                                                                      d->device_id, &error);

		if (session == NULL)
			lattice_lrg_form_say(form, error->message);
		else
			lattice_lrg_open_verification(self, session);
	}
	else if (strcmp(id, "signout") == 0)
		lattice_lrg_ask_full(form, "Sign out this session?",
		                     "It loses access to your account and your encrypted messages. Your homeserver may ask for your "
		                     "password.", "Sign out", on_sign_out, lattice_lrg_form_ref(form),
		                     (GDestroyNotify)lattice_lrg_form_unref);
}

static void
device_closed(
	LatticeLrgForm *form
){
	unwatch_devices(&((DeviceData *)form->data)->watch);
}

static const LatticeLrgFormFuncs device_funcs = {
	.name = "device", .fill = device_fill, .set = device_set, .act = device_act, .closed = device_closed
};

static void
open_device(
	LatticeLrgBackend *self,
	const gchar       *user_id,
	const gchar       *device_id
){
	DeviceData *d = g_new0(DeviceData, 1);
	g_autoptr(LatticeDevice) device = NULL;
	g_autofree gchar *label = NULL;
	LatticeLrgForm *form;

	d->user_id = g_strdup(user_id);
	d->device_id = g_strdup(device_id);
	device = find_device(self, d);
	label = device != NULL ? lattice_device_dup_label(device) : g_strdup(device_id);
	form = lattice_lrg_open_form(self, &device_funcs, label, d, device_data_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	watch_devices(&d->watch, form, self->security, d->user_id);
}

static void
add_devices(
	LatticeLrgForm *form,
	const gchar    *user_id
){
	GListModel *all = lattice_security_center_get_devices(form->self->security, user_id);
	guint i;

	for (i = 0; all != NULL && i < g_list_model_get_n_items(all); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(all, i);
		g_autofree gchar *label = lattice_device_dup_label(device);
		g_autofree gchar *id = g_strconcat("device:", lattice_device_get_device_id(device), NULL);
		gint64 seen = lattice_device_get_last_seen(device);
		g_autofree gchar *when = seen > 0 ? lattice_text_time_label(seen, LATTICE_TIME_FORMAT_24H) : NULL;
		g_autofree gchar *detail = when != NULL ? g_strdup_printf("%s \xc2\xb7 seen %s", lattice_device_get_device_id(device), when)
		                           : g_strdup(lattice_device_get_device_id(device));
		LatticeLrgFormRow *row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, NULL, id, label, detail);

		row->value = g_strdup(lattice_device_get_is_current(device) ? "this session" : lattice_device_get_verified(device)
		                      ? "verified" : lattice_device_get_blocked(device) ? "blocked"
		                      : lattice_device_get_locally_verified(device) ? "verified here" : "not verified");
	}
}

/* ── another person's sessions ────────────────────────────────────────── */

typedef struct
{
	gchar *user_id;
	gchar *room_id;    /* where they were looked up: a request goes there */
	Watch  watch;
} Person;

static void
person_free(
	gpointer data
){
	Person *p = data;

	unwatch_devices(&p->watch);
	g_free(p->user_id);
	g_free(p->room_id);
	g_free(p);
}

static void
person_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	const Person *who = form->data;
	const gchar *user_id = who->user_id;
	LatticeTrustLevel trust;

	if (self->security == NULL)
		return;
	trust = lattice_security_center_get_user_trust(self->security, user_id);
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
	                           trust == LATTICE_TRUST_LEVEL_VERIFIED ? "You verified this person."
	                           : trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED
	                           ? "This person's identity changed since you verified them. They may have reset it, or somebody "
	                             "pretends to be them: verify again, or accept the new one."
	                           : "You have not verified this person.", NULL);
	if (trust != LATTICE_TRUST_LEVEL_VERIFIED && who->room_id != NULL)
		(void)button(form, "verify", "Verify this person", "Compare emoji with them, best face to face.", "Verify");
	if (trust == LATTICE_TRUST_LEVEL_IDENTITY_CHANGED)
		(void)button(form, "acknowledge", "Accept the new identity", "Without verifying it: the warning goes, trust does not come "
		             "back.", "Accept");
	heading(form, "Their sessions", NULL);
	add_devices(form, user_id);
}

static void
person_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	const Person *who = form->data;
	const gchar *user_id = who->user_id;
	g_autoptr(GError) error = NULL;

	if (g_str_has_prefix(id, "device:"))
		open_device(self, user_id, id + 7);
	else if (strcmp(id, "verify") == 0)
	{
		g_autoptr(LatticeVerificationSession) session = lattice_security_center_verify_user(self->security, who->room_id, user_id,
		                                                                                    &error);

		if (session == NULL)
			lattice_lrg_form_say(form, error->message);
		else
			lattice_lrg_open_verification(self, session);
	}
	else if (strcmp(id, "acknowledge") == 0)
	{
		if (!lattice_security_center_acknowledge_identity(self->security, user_id, &error))
			lattice_lrg_form_say(form, error->message);
		lattice_lrg_form_update(form);
	}
}

static void
person_closed(
	LatticeLrgForm *form
){
	unwatch_devices(&((Person *)form->data)->watch);
}

static const LatticeLrgFormFuncs person_funcs = {
	.name = "person", .fill = person_fill, .act = person_act, .closed = person_closed
};

void
lattice_lrg_open_devices_of(
	LatticeLrgBackend *self,
	const gchar       *room_id,
	const gchar       *user_id
){
	Person *who;
	LatticeLrgForm *form;

	lattice_lrg_security_follow(self);
	if (self->security == NULL)
		lattice_lrg_set_status(self, "Sign in to see that");
	else
	{
		who = g_new0(Person, 1);
		who->user_id = g_strdup(user_id);
		who->room_id = g_strdup(room_id);
		form = lattice_lrg_open_form(self, &person_funcs, user_id, who, person_free);
		if (form != NULL)
			watch_devices(&who->watch, form, self->security, who->user_id);
	}
}

/* ── the new recovery key ─────────────────────────────────────────────── */

static void
key_fill(
	LatticeLrgForm *form
){
	LatticeLrgFormRow *row;

	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL,
	                           "This is the only time it is shown. With it you can read your encrypted messages and prove who you "
	                           "are on a new session. Anyone who has it can do the same; lattice keeps no copy.", NULL);
	/* the key is good and must be saved, but not all of it worked */
	if (form->self->recovery_warning != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "key-warning", form->self->recovery_warning, NULL);
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "key", NULL, NULL);
	row->height = 110.0;
	(void)button(form, "copy", "Copy it", "Into a password manager, then clear the clipboard.", "Copy");
	(void)button(form, "saved", "I saved it", "It is wiped from memory.", "I saved it");
}

/* One letter at a time: no cache ever holds the key. */
static void
key_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	const gchar *key = self->recovery_key;
	GrlColor fg = lattice_lrg_color(self->palette.text, 1.0);
	GrlColor line = lattice_lrg_color(self->palette.highlight, 0.5);
	gfloat step = 13.0f;
	guint per_line = MAX(5, (guint)((width - 32.0f) / step) / 5 * 5);
	guint i;

	(void)form;
	(void)id;
	lrg_paint_list_border(list, x, y + 4.0f, width, 100.0f, 12.0f, 1.0f, &line);
	for (i = 0; key != NULL && key[i] != '\0'; i++)
	{
		gchar letter[2] = { key[i], '\0' };

		if (key[i] != ' ')
			lattice_lrg_paint_label(self, list, letter, x + 16.0f + (gfloat)(i % per_line) * step,
			                        y + 18.0f + (gfloat)(i / per_line) * 26.0f, 0.0f, 18.0f, LRG_FACE_MONO, &fg);
	}
}

static void
key_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;

	if (strcmp(id, "copy") == 0)
	{
		if (self->has_window && self->recovery_key != NULL)
			SetClipboardText(self->recovery_key);
		lattice_lrg_form_say(form, "Copied");
	}
	else if (strcmp(id, "saved") == 0)
	{
		if (self->recovery_key != NULL)
			lattice_secret_free(g_steal_pointer(&self->recovery_key));
		g_clear_pointer(&self->recovery_warning, g_free);
		lattice_lrg_close_form(form);
	}
}

static gboolean
key_may_close(
	LatticeLrgForm *form
){
	lattice_lrg_form_say(form, "Save it first: it is not shown again");
	return FALSE;
}

static const LatticeLrgFormFuncs key_funcs = {
	.name = "recovery-key", .fill = key_fill, .act = key_act, .may_close = key_may_close, .draw = key_draw
};

static void
show_recovery_key(
	LatticeLrgBackend *self
){
	LatticeLrgForm *form = lattice_lrg_open_form(self, &key_funcs, "Save your recovery key", NULL, NULL);

	if (form != NULL)
		form->small = TRUE;
}

/* ── security and privacy ─────────────────────────────────────────────── */

typedef struct
{
	LatticeSecurityCenter *center;     /* the one it was opened for */
	gulong                 notify_id;
	Watch                  watch;      /* the account's own sessions */
} Center;

static void
center_free(
	gpointer data
){
	Center *c = data;

	unwatch_devices(&c->watch);
	g_clear_signal_handler(&c->notify_id, c->center);
	g_object_unref(c->center);
	g_free(c);
}

static void
on_setup(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	LatticeLrgBackend *self = form->self;
	g_autoptr(GError) error = NULL;
	gchar *key = lattice_security_center_setup_recovery_finish(LATTICE_SECURITY_CENTER(source), result, &error);

	if (key == NULL)
		lattice_lrg_form_say(form, error->message);
	else if (self->app == NULL)
		lattice_secret_free(key);
	else
	{
		if (self->recovery_key != NULL)
			lattice_secret_free(self->recovery_key);
		self->recovery_key = key;
		g_free(self->recovery_warning);
		self->recovery_warning = g_strdup(lattice_security_center_get_recovery_warning(LATTICE_SECURITY_CENTER(source)));
		lattice_lrg_form_say(form, NULL);
		lattice_lrg_form_update(form);
		/* with the lock closed it is shown after */
		if (!lattice_lrg_is_locked(self))
			show_recovery_key(self);
	}
	lattice_lrg_form_unref(form);
}

static const gchar *
backup_text(
	LatticeSecurityCenter *s
){
	/* on, but only this session can open it: not what "on" promises */
	if (lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED)
		return "On, but its key is only on this session: your recovery key does not open it.";
	switch (lattice_security_center_get_key_backup(s))
	{
	case LATTICE_KEY_BACKUP_NONE:
		return "Off: keys exist only on your sessions.";
	case LATTICE_KEY_BACKUP_UNTRUSTED:
		return "A backup exists but is not trusted; nothing is uploaded to it.";
	case LATTICE_KEY_BACKUP_TRUSTED_NO_KEY:
		return "On; restoring on this session needs your recovery key.";
	case LATTICE_KEY_BACKUP_ENABLED:
		return "On: new keys are backed up, encrypted.";
	default:
		return "Checking\xe2\x80\xa6";
	}
}

static void
security_fill(
	LatticeLrgForm *form
){
	LatticeLrgBackend *self = form->self;
	LatticeSecurityCenter *s = self->security;
	LatticeCrossSigningState identity;
	LatticeKeyBackupState backup;
	LatticeDehydratedState offline;
	gboolean not_stored;
	g_autofree gchar *summary = NULL;
	g_autofree gchar *print = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *kept = NULL;
	LatticeLrgFormRow *row;

	if (s == NULL)
		return;
	identity = lattice_security_center_get_cross_signing(s);
	backup = lattice_security_center_get_key_backup(s);
	offline = lattice_security_center_get_dehydrated_state(s);
	not_stored = lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED;
	summary = lattice_security_center_dup_summary(s);
	print = grouped(lattice_security_center_get_fingerprint(s));
	line = g_strdup_printf("%s\nSession %s\nFingerprint %s", summary,
	                       lattice_security_center_get_device_id(s) != NULL ? lattice_security_center_get_device_id(s) : "(none)",
	                       *print != '\0' ? print : "(none)");
	(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, line, NULL);
	if (identity == LATTICE_CROSS_SIGNING_UNTRUSTED || backup == LATTICE_KEY_BACKUP_TRUSTED_NO_KEY ||
	    offline == LATTICE_DEHYDRATED_NEEDS_KEY)
	{
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SECRET, NULL, "unlock-key", "Enter your recovery key",
		                           "It verifies this session and opens your backup. Or verify it from another session below.");
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SECRET, NULL, "unlock-passphrase", "Or your recovery passphrase",
		                           NULL);
	}

	heading(form, "Recovery", "Your recovery key restores your identity and your messages if you lose your sessions.");
	if (lattice_security_center_get_has_secret_storage(s))
	{
		/* "set up" is said when the recovery key opens the messages too */
		const gchar *missing = lattice_security_center_get_recovery_warning(s) != NULL
		                       ? lattice_security_center_get_recovery_warning(s)
		                       : not_stored ? "Your recovery key does not open your key backup yet."
		                       : backup == LATTICE_KEY_BACKUP_NONE
		                       ? "Your recovery key restores your identity, but key backup is off: not your messages." : NULL;

		if (missing != NULL)
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, "incomplete", missing, NULL);
		row = button(form, "reset", missing != NULL ? "Recovery is not complete" : "Recovery is set up", "Resetting makes a new identity and a new key. Everyone who verified you "
		             "has to do it again.", "Reset\xe2\x80\xa6");
		row->danger = TRUE;
	}
	else
	{
		(void)button(form, "setup", "Set up recovery", "Without it, losing your sessions loses your history.", "Set up");
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SECRET, NULL, "setup-passphrase", "With a passphrase as well",
		                           "Easier to remember than the key; you get both.");
	}

	heading(form, "Key backup", NULL);
	if (backup == LATTICE_KEY_BACKUP_NONE)
		(void)button(form, "backup", "Message keys", backup_text(s), "Turn on");
	else
	{
		row = button(form, "restore", "Message keys", backup_text(s), "Restore");
		row->enabled = backup == LATTICE_KEY_BACKUP_ENABLED && !lattice_security_center_is_restoring(s);
	}
	/* without a secret storage there is nowhere to put it: set up, above */
	if (not_stored && lattice_security_center_get_has_secret_storage(s))
		(void)button(form, "store-key", "Store the backup's key", "With your recovery key: it opens the backup then.", "Store");
	if (lattice_security_center_is_restoring(s))
	{
		guint total = 0;
		guint imported = 0;
		guint failed = 0;
		gdouble share = lattice_security_center_get_restore_progress(s, &total, &imported, &failed);
		g_autofree gchar *text = share < 0.0 ? g_strdup("Downloading the backup\xe2\x80\xa6")
		                         : g_strdup_printf("%u of %u keys%s", imported + failed, total, failed > 0 ? ", some failed" : "");

		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "progress", NULL, NULL);
		row->height = 26.0;
		(void)button(form, "stop-restore", "Restoring", text, "Stop");
	}

	heading(form, "Offline messages", NULL);
	kept = lattice_security_center_dup_dehydrated_summary(s);
	row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_SWITCH, NULL, "offline", "Keep receiving keys while offline", kept);
	row->value = g_strdup(offline == LATTICE_DEHYDRATED_ACTIVE || offline == LATTICE_DEHYDRATED_REHYDRATED ||
	                      lattice_config_get_boolean(self->config, "security.dehydrated_device") ? "true" : "false");
	row->enabled = offline != LATTICE_DEHYDRATED_UNAVAILABLE;
	row->protects = TRUE;

	heading(form, "Sessions", "Verify your sessions so they can read your encrypted messages; sign out those you do not know.");
	row = button(form, "link", "Link a new device", lattice_security_center_get_has_cross_signing_keys(s)
	             ? "Sign in on another device with a QR code; it is verified at once."
	             : "Needs this session to hold your cross-signing keys.", "Link\xe2\x80\xa6");
	row->enabled = lattice_security_center_get_has_cross_signing_keys(s);
	add_devices(form, NULL);
}

static void
security_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	LatticeLrgBackend *self = form->self;

	if (self->security == NULL)
		return;
	if (strcmp(id, "offline") == 0)
	{
		/* the same question the preferences ask */
		lattice_lrg_change_setting(form, "security.dehydrated_device", value);
		return;
	}
	if (*value == '\0')
		return;
	if (strcmp(id, "setup-passphrase") == 0)
	{
		lattice_lrg_form_say(form, "Setting up recovery\xe2\x80\xa6");
		lattice_security_center_setup_recovery_async(self->security, value, FALSE, NULL, on_setup,
		                                             lattice_lrg_form_ref(form));
	}
	else if (g_str_has_prefix(id, "unlock-"))
	{
		lattice_lrg_form_say(form, "Unlocking\xe2\x80\xa6");
		lattice_security_center_unlock_async(self->security, value, strcmp(id, "unlock-passphrase") == 0, NULL, on_done,
		                                     lattice_lrg_form_ref(form));
	}
}

static void
on_reset(
	LatticeLrgBackend *self,
	gboolean           yes,
	gpointer           user_data
){
	LatticeLrgForm *form = user_data;

	(void)self;
	(void)yes;
	/* the identity the question was about, never that of an account chosen since */
	if (!form->closed)
	{
		lattice_lrg_form_say(form, "Making a new identity\xe2\x80\xa6");
		lattice_security_center_setup_recovery_async(((Center *)form->data)->center, NULL, TRUE, NULL, on_setup, lattice_lrg_form_ref(form));
	}
	lattice_lrg_form_unref(form);
}

static void
security_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	LatticeLrgBackend *self = form->self;
	LatticeSecurityCenter *s = self->security;
	g_autoptr(GError) error = NULL;

	if (s == NULL)
		return;
	if (g_str_has_prefix(id, "device:"))
		open_device(self, lattice_security_center_get_user_id(s), id + 7);
	else if (strcmp(id, "setup") == 0)
	{
		lattice_lrg_form_say(form, "Setting up recovery\xe2\x80\xa6");
		lattice_security_center_setup_recovery_async(s, NULL, FALSE, NULL, on_setup, lattice_lrg_form_ref(form));
	}
	else if (strcmp(id, "reset") == 0)
		lattice_lrg_ask_full(form, "Reset your encryption identity?",
		                     "Everyone who verified you will see that your identity changed and must verify you again. Your old "
		                     "recovery key stops working. Do this only if you lost it.", "Reset", on_reset,
		                     lattice_lrg_form_ref(form), (GDestroyNotify)lattice_lrg_form_unref);
	else if (strcmp(id, "backup") == 0)
		lattice_security_center_enable_backup_async(s, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "store-key") == 0)
		lattice_security_center_store_backup_key_async(s, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "restore") == 0)
		lattice_security_center_restore_backup_async(s, NULL, NULL, on_done, lattice_lrg_form_ref(form));
	else if (strcmp(id, "stop-restore") == 0)
		(void)lattice_security_center_cancel_restore(s);
	else if (strcmp(id, "link") == 0)
	{
		g_autoptr(LatticeQrLogin) login = lattice_app_get_demo(self->app) ? lattice_qr_login_new_demo(FALSE)
		                                  : lattice_qr_login_new_link(lattice_app_get_active_account(self->app), &error);

		if (login == NULL)
			lattice_lrg_form_say(form, error->message);
		else
			lattice_lrg_open_qr_login(self, login);
	}
}

static void
security_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	LatticeLrgBackend *self = view->lattice;
	gdouble share = self->security != NULL ? lattice_security_center_get_restore_progress(self->security, NULL, NULL, NULL) : 0.0;
	GrlColor hot = lattice_lrg_color(self->palette.highlight, 1.0);
	GrlColor soft = lattice_lrg_color(self->palette.dim, 0.3);

	(void)form;
	(void)id;
	lrg_paint_list_rect(list, x, y + 10.0f, width, 6.0f, 3.0f, &soft);
	if (share > 0.0)
		lrg_paint_list_rect(list, x, y + 10.0f, width * (gfloat)MIN(share, 1.0), 6.0f, 3.0f, &hot);
}

static void
security_closed(
	LatticeLrgForm *form
){
	Center *center = form->data;

	unwatch_devices(&center->watch);
	g_clear_signal_handler(&center->notify_id, center->center);
}

static const LatticeLrgFormFuncs security_funcs = {
	.name = "security", .fill = security_fill, .set = security_set, .act = security_act, .closed = security_closed,
	.draw = security_draw
};

static void
on_center_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_lrg_form_update(user_data);
}

void
lattice_lrg_open_security(
	LatticeLrgBackend *self
){
	Center *center;
	LatticeLrgForm *form;

	lattice_lrg_security_follow(self);
	if (self->security == NULL)
	{
		lattice_lrg_set_status(self, "Sign in to manage encryption");
		return;
	}
	center = g_new0(Center, 1);
	center->center = g_object_ref(self->security);
	form = lattice_lrg_open_form(self, &security_funcs, "Security and privacy", center, center_free);
	if (form == NULL)
		return;
	center->notify_id = g_signal_connect(self->security, "notify", G_CALLBACK(on_center_notify), form);
	watch_devices(&center->watch, form, self->security, lattice_security_center_get_user_id(self->security));
	if (!lattice_app_get_demo(self->app))
		lattice_security_center_refresh_async(self->security, NULL, on_done, lattice_lrg_form_ref(form));
}

/* ── signing in with a code, either side ──────────────────────────────── */

typedef struct
{
	LatticeQrLogin *login;
	gulong          notify_id;
	GBytes         *qr;
	guint           width;
} Link;

static void
link_free(
	gpointer data
){
	Link *l = data;

	g_clear_signal_handler(&l->notify_id, l->login);
	g_clear_pointer(&l->qr, g_bytes_unref);
	g_object_unref(l->login);
	g_free(l);
}

static void
link_fill(
	LatticeLrgForm *form
){
	Link *l = form->data;
	LatticeLrgFormRow *row;
	const gchar *status = lattice_qr_login_get_status_text(l->login);
	g_autofree gchar *text = NULL;

	if (status != NULL)
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, status, NULL);
	g_clear_pointer(&l->qr, g_bytes_unref);
	switch (lattice_qr_login_get_state(l->login))
	{
	case LATTICE_QR_LOGIN_STATE_IDLE:
		(void)button(form, "show", "Show a code", "The other device scans it.", "Show");
		if (lattice_qr_can_decode())
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "scan", "Scan its code from a picture",
			                           "The path of a photo or a screenshot of the other device's code.");
		if (lattice_qr_can_decode())
			(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ITEM, NULL, "choose:scan", "Choose the picture\xe2\x80\xa6", NULL);
		if (lattice_lrg_scan_is_available())
			(void)button(form, "camera", "Scan its code with the camera", "It opens now, and closes with the first code.", "Scan");
		break;
	case LATTICE_QR_LOGIN_STATE_SHOWING:
		l->qr = lattice_qr_login_get_qr_modules(l->login, &l->width);
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "qr", NULL, NULL);
		row->height = 320.0;
		break;
	case LATTICE_QR_LOGIN_STATE_CONFIRM_CODE:
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_ENTRY, NULL, "code", "The two digits the other device shows",
		                           "Only go on when they are the same: otherwise somebody else scanned the code.");
		break;
	case LATTICE_QR_LOGIN_STATE_SHOW_CODE:
		row = lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_DRAWN, NULL, "digits", NULL, NULL);
		row->height = 80.0;
		(void)lattice_lrg_form_add(form->rows, LATTICE_LRG_FORM_TEXT, NULL, NULL, "Type these two digits on the other device.",
		                           NULL);
		break;
	default:
		break;
	}
	if (lattice_qr_login_get_verification_uri(l->login) != NULL)
	{
		text = g_strdup_printf("%s%s%s", lattice_qr_login_get_verification_uri(l->login),
		                       lattice_qr_login_get_user_code(l->login) != NULL ? "\nCode: " : "",
		                       lattice_qr_login_get_user_code(l->login) != NULL ? lattice_qr_login_get_user_code(l->login) : "");
		(void)button(form, "open", "Allow it in your browser", text, "Open");
	}
	(void)button(form, "close", lattice_qr_login_get_state(l->login) == LATTICE_QR_LOGIN_STATE_DONE ? "Done" : "Stop", NULL,
	             lattice_qr_login_get_state(l->login) == LATTICE_QR_LOGIN_STATE_DONE ? "Close" : "Cancel");
}

static void
on_link_ended(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;

	if (!lattice_qr_login_finish(LATTICE_QR_LOGIN(source), result, &error) &&
	    !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		lattice_lrg_form_say(form, error->message);
	lattice_lrg_form_update(form);
	lattice_lrg_form_unref(form);
}

static void
on_link_scanned(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeLrgForm *form = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) payload = lattice_qr_decode_finish(result, &error);

	(void)source;
	if (payload == NULL)
		lattice_lrg_form_say(form, error->message);
	else if (!form->closed)
		lattice_qr_login_start_async(((Link *)form->data)->login, payload, form->cancel, on_link_ended,
		                             lattice_lrg_form_ref(form));
	lattice_lrg_form_unref(form);
}

static void
on_device_scanned(
	LatticeLrgForm *form,
	GBytes         *payload
){
	lattice_qr_login_start_async(((Link *)form->data)->login, payload, form->cancel, on_link_ended, lattice_lrg_form_ref(form));
}

static void
link_set(
	LatticeLrgForm *form,
	const gchar    *id,
	const gchar    *value
){
	Link *l = form->data;
	g_autoptr(GError) error = NULL;

	if (strcmp(id, "code") == 0)
	{
		gint64 code = -1;

		if (!g_ascii_string_to_signed(value, 10, 0, 99, &code, NULL))
			lattice_lrg_form_say(form, "Two digits");
		else if (!lattice_qr_login_confirm_check_code(l->login, (guint)code, &error))
			lattice_lrg_form_say(form, error->message);
	}
	else if (strcmp(id, "scan") == 0 && *value != '\0')
	{
		g_autofree gchar *path = lattice_path_expand(value);

		lattice_qr_decode_file_async(path, NULL, on_link_scanned, lattice_lrg_form_ref(form));
	}
}

static void
link_act(
	LatticeLrgForm *form,
	const gchar    *id
){
	Link *l = form->data;

	if (strcmp(id, "camera") == 0)
	{
		lattice_lrg_open_scan(form, NULL, on_device_scanned);
		return;
	}
	if (strcmp(id, "show") == 0)
		lattice_qr_login_start_async(l->login, NULL, form->cancel, on_link_ended, lattice_lrg_form_ref(form));
	else if (strcmp(id, "open") == 0)
		lattice_lrg_open_uri(form->self, lattice_qr_login_get_verification_uri(l->login));
	else
		lattice_lrg_close_form(form);
}

static void
link_draw(
	LatticeLrgView *view,
	LatticeLrgForm *form,
	const gchar    *id,
	LrgPaintList   *list,
	gfloat          x,
	gfloat          y,
	gfloat          width
){
	Link *l = form->data;

	if (strcmp(id, "qr") == 0 && l->qr != NULL)
		paint_qr(list, l->qr, l->width, x + (width - 310.0f) * 0.5f, y + 4.0f, 310.0f);
	else if (strcmp(id, "digits") == 0)
	{
		g_autofree gchar *text = g_strdup_printf("%02u", lattice_qr_login_get_check_code(l->login));
		GrlColor fg = lattice_lrg_color(view->lattice->palette.highlight, 1.0);
		gfloat w = lattice_lrg_label_width(view->lattice, text, 44.0f, LRG_FACE_BOLD);

		lattice_lrg_paint_label(view->lattice, list, text, x + (width - w) * 0.5f, y + 12.0f, 0.0f, 44.0f, LRG_FACE_BOLD, &fg);
	}
}

static gboolean
check_later(
	gpointer user_data
){
	LatticeLrgBackend *self = user_data;

	if (self->app != NULL)
		lattice_lrg_accounts_check(self);
	return G_SOURCE_REMOVE;
}

static void
link_closed(
	LatticeLrgForm *form
){
	Link *l = form->data;

	g_clear_signal_handler(&l->notify_id, l->login);
	lattice_qr_login_cancel(l->login);
	/* nobody signed in after all: back to that page */
	if (lattice_qr_login_get_is_new_device(l->login) && form->self->app != NULL && !lattice_lrg_is_locked(form->self))
		g_idle_add_full(G_PRIORITY_DEFAULT, check_later, g_object_ref(form->self), g_object_unref);
}

static const LatticeLrgFormFuncs link_funcs = {
	.name = "qr-login", .fill = link_fill, .set = link_set, .act = link_act, .closed = link_closed, .draw = link_draw
};

void
lattice_lrg_open_qr_login(
	LatticeLrgBackend *self,
	LatticeQrLogin    *login
){
	Link *l = g_new0(Link, 1);
	LatticeLrgForm *form;

	l->login = g_object_ref(login);
	form = lattice_lrg_open_form(self, &link_funcs, lattice_qr_login_get_is_new_device(login) ? "Sign in with a QR code"
	                             : "Link a new device", l, link_free);
	if (form == NULL)
		return;
	form->small = TRUE;
	l->notify_id = g_signal_connect(login, "notify", G_CALLBACK(on_center_notify), form);
}

/* ── following the account ────────────────────────────────────────────── */

/* Whether something would be interrupted by a request. */
static gboolean
in_the_way(
	LatticeLrgBackend *self
){
	const gchar *text = self->pane->entry != NULL && lrg_canvas_get_focused_widget(self->canvas) == LRG_WIDGET(self->pane->entry)
	                    ? lrg_text_area_get_text(self->pane->entry) : "";

	return lattice_lrg_is_locked(self) || lattice_lrg_is_covered(self) || *text != '\0' ||
	       lattice_lrg_menu_is_open(self) || lattice_lrg_picker_is_open(self) || lattice_lrg_viewer_is_open(self) ||
	       lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT;
}

/*
 * lattice_lrg_security_poll:
 *
 * Once a frame: opens what waited until nothing is in the way, a request to
 * verify or a recovery key the lock had covered.
 */
void
lattice_lrg_security_poll(
	LatticeLrgBackend *self
){
	g_autoptr(LatticeVerificationSession) session = NULL;

	if (self->recovery_key != NULL && !lattice_lrg_is_locked(self) && !lattice_lrg_is_covered(self))
	{
		show_recovery_key(self);
		return;
	}
	if (self->asked == NULL)
		return;
	if (lattice_verification_session_is_finished(self->asked))
	{
		g_clear_object(&self->asked);
		return;
	}
	if (in_the_way(self))
		return;
	session = g_steal_pointer(&self->asked);
	open_verification(self, session, TRUE);
}

static void
on_requested(
	LatticeSecurityCenter      *center,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	LatticeLrgBackend *self = user_data;

	(void)center;
	g_set_object(&self->asked, session);
	if (in_the_way(self) && !lattice_lrg_is_locked(self))
		lattice_lrg_set_status(self, lattice_verification_session_get_is_self(session)
		                       ? "Another of your sessions asks to verify this one"
		                       : "Somebody asks to verify you");
	lattice_lrg_wake(self);
}

static void
on_security_changed(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	/* the banner may have come or gone */
	lattice_lrg_shell_relayout(user_data);
}

/* Listens to the active account's center. */
void
lattice_lrg_security_follow(
	LatticeLrgBackend *self
){
	LatticeSecurityCenter *now = lattice_app_get_security(self->app);

	if (now == self->security)
		return;
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	/* what is open is about the account that was */
	if (self->security != NULL && !lattice_lrg_is_locked(self))
		lattice_lrg_close_forms(self);
	g_set_object(&self->security, now);
	g_clear_object(&self->asked);
	if (now == NULL)
		return;
	g_signal_connect(now, "verification-requested", G_CALLBACK(on_requested), self);
	g_signal_connect(now, "notify", G_CALLBACK(on_security_changed), self);
	lattice_lrg_shell_relayout(self);
}

void
lattice_lrg_security_stop(
	LatticeLrgBackend *self
){
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	g_clear_object(&self->asked);
	if (self->recovery_key != NULL)
		lattice_secret_free(g_steal_pointer(&self->recovery_key));
	g_clear_pointer(&self->recovery_warning, g_free);
}

/* What a new sign-in should do next, or NULL. */
const gchar *
lattice_lrg_security_hint(
	LatticeLrgBackend *self
){
	if (self->security == NULL)
		return NULL;
	if (lattice_security_center_needs_verification(self->security) &&
	    lattice_security_center_is_unsigned(self->security))
		return "Others still see this session as unverified: enter your recovery key to finish";
	if (lattice_security_center_needs_verification(self->security))
		return "Verify this session to read your encrypted history and be trusted by others";
	if (lattice_security_center_needs_setup(self->security))
		return "Set up recovery so you never lose access to your encrypted messages";
	return NULL;
}
