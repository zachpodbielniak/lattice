/* lattice-tui-security.c - the terminal's security overlay, verification and send confirmation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Presentation of liblattice's LatticeSecurityCenter and
 * LatticeVerificationSession, as three overlays:
 *
 *   security      this session (verified or not, fingerprint), recovery,
 *                 key backup, the status line and the session list;
 *                 u recovery key, p passphrase, R restore (a text
 *                 progress bar while it runs; C cancels it), b backup on,
 *                 s set up recovery, X reset, v verify, n rename,
 *                 d sign out the selected session; K stores the backup's
 *                 key in the secret storage; o keeps receiving
 *                 keys while offline (security.dehydrated_device, asks
 *                 first), L links a new device (sign in with QR), M
 *                 opens account settings (lattice-tui-qr-login.c)
 *   verification  the library's status line, then the seven emoji with
 *                 their names (or the three numbers with #); a accept,
 *                 s compare emoji, y they match, n they don't, Esc
 *                 cancels.  When the other side shows a QR code, f asks
 *                 for the path of a photo or screenshot of it (PNG, JPEG,
 *                 PGM...); liblattice decodes it (zbar, binary mode) and
 *                 checks it.  A terminal has no camera.
 *   send confirm  the library's "unverified sessions" message: y send
 *                 anyway, v who they are (room info, where v verifies),
 *                 Esc keep the text.  The answer is for the one thing
 *                 that was refused, in the room it was for
 *                 (lattice_tui_send_confirm_ask())
 *
 * Secrets typed here (recovery key, passphrase) are masked on screen and
 * wiped from the line editor as soon as they are handed to the library.
 * The recovery key from "set up" is shown once and wiped when the user
 * confirms they saved it.  Every string from the network is drawn with
 * lattice_tui_draw_text(), which drops control characters.
 */

#include "lattice-tui-private.h"

#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

#define EDIT_MAX (512)

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

static void
set_ov_status(
	LatticeTuiBackend *self,
	const gchar       *text
){
	g_free(self->ov_status);
	self->ov_status = g_strdup(text);
	lattice_tui_queue_redraw(self);
}

/* ── following the active account ────────────────────────────────────── */

/**
 * lattice_tui_can_interrupt:
 * @self: the backend
 *
 * Whether something that comes by itself (a verification request, a
 * ringing call, a question about a message) may take over the screen and
 * the keys now: nothing else is open (or only the security overlay, with
 * nothing asked or shown once), the client is on screen (no lock page, no
 * external editor) and the user is not typing (a prompt, a key sequence,
 * the filter, a voice message, or a composer that holds text).  Otherwise
 * it waits: lattice_tui_poll_waiting().
 */
gboolean
lattice_tui_can_interrupt(
	LatticeTuiBackend *self
){
	if (lattice_tui_lock_hides(self) || self->lock_setting || self->help || self->voice_recorder != NULL)
		return FALSE;
	if (self->minibuffer != NULL && lattice_minibuffer_get_state(self->minibuffer) == LATTICE_MINIBUFFER_PROMPT)
		return FALSE;
	if (self->keymap != NULL && lattice_keymap_get_pending(self->keymap) != NULL)
		return FALSE;
	if (self->overlay == TUI_OVERLAY_SECURITY)
		return !self->ov_editing && self->ov_confirm == NULL && self->recovery_key == NULL;
	if (self->overlay != TUI_OVERLAY_NONE)
		return FALSE;
	if (self->mode == TUI_MODE_FILTER)
		return FALSE;
	if (self->mode == TUI_MODE_INSERT && self->line != NULL && self->line->len > 0)
		return FALSE;
	return TRUE;
}

/* Lets go of the followed verification (it goes on, or has ended). */
static void
verify_drop(
	LatticeTuiBackend *self
){
	if (self->verify != NULL)
		g_signal_handlers_disconnect_by_data(self->verify, self);
	g_clear_object(&self->verify);
}

/* The newest verification still in progress (transfer full), or NULL. */
static LatticeVerificationSession *
verify_newest(
	LatticeTuiBackend *self
){
	GListModel *sessions;
	guint n;

	if (self->security == NULL)
		return NULL;
	sessions = lattice_security_center_get_sessions(self->security);
	for (n = g_list_model_get_n_items(sessions); n > 0; n--)
	{
		LatticeVerificationSession *s = g_list_model_get_item(sessions, n - 1);

		if (!lattice_verification_session_is_finished(s))
			return s;
		g_object_unref(s);
	}
	return NULL;
}

/* Opens the prompt for the waiting request by itself, with a grace period. */
static void
verify_show_now(
	LatticeTuiBackend *self
){
	self->verify_pending = FALSE;
	lattice_tui_verify_open(self);
	if (self->overlay == TUI_OVERLAY_VERIFY)
		self->verify_shown_at = g_get_monotonic_time();
}

/*
 * on_requested:
 *
 * Someone asks to verify us.  Like Element and the GTK frontend, the
 * prompt opens at once, unless the user is in the middle of something:
 * then the status line says so and the prompt opens as soon as they are
 * done (lattice_tui_verify_poll()).  A verification that is still going
 * on is one of those things: it keeps its place, so the emoji compared
 * and the "they match" pressed are always the same session's.
 */
static void
on_requested(
	LatticeSecurityCenter      *security,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	LatticeTuiBackend *self = user_data;

	if (self->verify != NULL && lattice_verification_session_is_finished(self->verify) &&
	    self->overlay != TUI_OVERLAY_VERIFY)
		verify_drop(self);
	if (self->verify == NULL)
		self->verify = g_object_ref(session);
	if (self->verify == session && lattice_tui_can_interrupt(self))
	{
		verify_show_now(self);
		return;
	}
	self->verify_pending = TRUE;
	lattice_tui_set_status(self, lattice_verification_session_get_is_self(session)
	                             ? "Another of your sessions asks to verify this one: press V"
	                             : "Someone asks to verify you: press V");
}

/**
 * lattice_tui_verify_poll:
 * @self: the backend
 *
 * After every batch of keys: opens a request that arrived while the user
 * was busy, once they no longer are (left insert mode, closed an
 * overlay).  A request that ended meanwhile is dropped.
 */
void
lattice_tui_verify_poll(
	LatticeTuiBackend *self
){
	/* a new recovery key nobody has seen yet comes first: nothing else
	 * will ever show it */
	if (self->recovery_key != NULL && self->overlay == TUI_OVERLAY_NONE && lattice_tui_can_interrupt(self))
	{
		lattice_tui_security_open(self);
		self->recovery_shown_at = g_get_monotonic_time();
		return;
	}
	if (!self->verify_pending || !lattice_tui_can_interrupt(self))
		return;
	/* the one before it is done: the next that waits */
	if (self->verify != NULL && lattice_verification_session_is_finished(self->verify))
		verify_drop(self);
	if (self->verify == NULL)
		self->verify = verify_newest(self);
	if (self->verify == NULL)
	{
		self->verify_pending = FALSE;
		return;
	}
	verify_show_now(self);
}

/**
 * lattice_tui_poll_waiting:
 * @self: the backend
 *
 * After every batch of keys, and when the client is on screen again: what
 * waited for the user to be done opens now, one thing at a time.
 */
void
lattice_tui_poll_waiting(
	LatticeTuiBackend *self
){
	lattice_tui_verify_poll(self);
	lattice_tui_call_poll(self);
	lattice_tui_held_poll(self);
}

/* LATTICE_TUI_VERIFY_REQUEST: Alice asks (the demo security center only). */
static gboolean
demo_request_fire(
	gpointer user_data
){
	LatticeTuiBackend *self = user_data;

	if (self->security != NULL)
		lattice_security_center_demo_request(self->security, "@alice:lattice.demo", "ALICEPHONE");
	lattice_tui_queue_redraw(self);
	return G_SOURCE_REMOVE;
}

/**
 * lattice_tui_verify_demo_hook:
 * @self: the backend
 *
 * Captures of the demo only.  LATTICE_TUI_VERIFY_REQUEST=1: Alice asks
 * to verify this session as soon as the frontend is up.
 * LATTICE_TUI_VERIFY_REQUEST=typing: she asks one second after the
 * composer first holds text, to show the "busy" path.  Called at start
 * and after every batch of keys; real accounts ignore it.
 */
void
lattice_tui_verify_demo_hook(
	LatticeTuiBackend *self
){
	const gchar *mode;

	if (self->verify_demo_armed)
		return;
	mode = g_getenv("LATTICE_TUI_VERIFY_REQUEST");
	if (mode == NULL || self->app == NULL || !lattice_app_get_demo(self->app))
		return;
	lattice_tui_security_follow(self);
	if (self->security == NULL)
		return;
	if (g_strcmp0(mode, "1") == 0)
	{
		self->verify_demo_armed = TRUE;
		demo_request_fire(self);
	}
	else if (g_strcmp0(mode, "typing") == 0 && self->line != NULL && self->line->len > 0)
	{
		self->verify_demo_armed = TRUE;
		g_timeout_add_full(G_PRIORITY_DEFAULT, 1000, demo_request_fire, g_object_ref(self), g_object_unref);
	}
}

static void
on_security_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self = user_data;
	gint hint;

	/* the new-login hints, once each time they become true: verify this
	 * session, or (a new account) set up recovery; other notifications
	 * of the center must not overwrite the status line again */
	hint = lattice_security_center_needs_verification(self->security) ? 1
	       : lattice_security_center_needs_setup(self->security) ? 2 : 0;
	if (hint != self->sec_hint)
	{
		self->sec_hint = hint;
		if (hint == 1 && self->overlay == TUI_OVERLAY_NONE)
			lattice_tui_set_status(self, "Verify this session: press E for Security & Privacy");
		else if (hint == 2 && self->overlay == TUI_OVERLAY_NONE)
			lattice_tui_set_status(self, "Set up recovery so others can verify you: press E, then s");
	}
	lattice_tui_queue_redraw(self);
}

/**
 * lattice_tui_security_follow:
 * @self: the backend
 *
 * Moves the request and status hooks to the active account's security
 * center.
 */
void
lattice_tui_security_follow(
	LatticeTuiBackend *self
){
	LatticeSecurityCenter *security;

	security = (self->app != NULL) ? lattice_app_get_security(self->app) : NULL;
	if (security == self->security)
		return;
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	/* another account: its verification is not this one's */
	verify_drop(self);
	self->verify_pending = FALSE;
	lattice_tui_overlay_dismiss(self, TUI_OVERLAY_VERIFY);
	if (security == NULL)
		return;
	self->security = g_object_ref(security);
	self->sec_hint = 0;
	g_signal_connect(security, "verification-requested", G_CALLBACK(on_requested), self);
	g_signal_connect(security, "notify", G_CALLBACK(on_security_notify), self);
	on_security_notify(NULL, NULL, self);
}

/**
 * lattice_tui_security_stop:
 * @self: the backend
 *
 * At the end of run(): drops the hooks and wipes a key still shown.
 */
void
lattice_tui_security_stop(
	LatticeTuiBackend *self
){
	if (self->security != NULL)
		g_signal_handlers_disconnect_by_data(self->security, self);
	g_clear_object(&self->security);
	verify_drop(self);
	if (self->recovery_key != NULL)
		lattice_secret_free(g_steal_pointer(&self->recovery_key));
	g_clear_pointer(&self->sec_device, g_free);
	lattice_tui_send_confirm_drop(self);
}

/* ── operations ──────────────────────────────────────────────────────── */

static void
on_op(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = user_data;
	g_autoptr(GError) error = NULL;

	/* a cancelled restore: the library's line says what was kept */
	if (!lattice_security_center_finish(LATTICE_SECURITY_CENTER(source), result, &error) &&
	    !(g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
	      lattice_security_center_get_status_text(LATTICE_SECURITY_CENTER(source)) != NULL))
		set_ov_status(self, error->message);
	else
		set_ov_status(self, lattice_security_center_get_status_text(LATTICE_SECURITY_CENTER(source)));
	g_object_unref(self);
}

static void
on_setup(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self = user_data;
	g_autoptr(GError) error = NULL;
	gchar *key;

	/* a key that was made comes back whatever failed after it: it opens
	 * the account's secret storage, and nothing else shows it again */
	key = lattice_security_center_setup_recovery_finish(LATTICE_SECURITY_CENTER(source), result, &error);
	if (key == NULL)
		set_ov_status(self, error->message);
	else if (self->app == NULL)
		lattice_secret_free(key);
	else
	{
		if (self->recovery_key != NULL)
			lattice_secret_free(self->recovery_key);
		self->recovery_key = key;
		/* the page comes by itself: a key meant for something else must
		 * not say "I saved it" */
		self->recovery_shown_at = g_get_monotonic_time();
		if (self->overlay != TUI_OVERLAY_SECURITY)
		{
			lattice_tui_set_status(self, "Your new recovery key is ready: press E (Alt+E) to see it");
			lattice_tui_verify_poll(self);
		}
		lattice_tui_queue_redraw(self);
	}
	g_object_unref(self);
}

/* The editor's text went to the library: wipe it. */
static void
edit_done(
	LatticeTuiBackend *self
){
	lattice_tui_wipe_string(self->ov_edit);
	self->ov_editing = FALSE;
	self->sec_edit = TUI_SEC_EDIT_NONE;
}

static void
start_edit(
	LatticeTuiBackend *self,
	TuiSecEdit         kind,
	const gchar       *initial
){
	lattice_tui_wipe_string(self->ov_edit);
	if (initial != NULL)
		g_string_assign(self->ov_edit, initial);
	self->sec_edit = kind;
	self->ov_editing = TRUE;
	g_clear_pointer(&self->ov_status, g_free);
	lattice_tui_queue_redraw(self);
}

/* The selected own session, or NULL. */
static LatticeDevice *
selected_device(
	LatticeTuiBackend *self
){
	GListModel *devices;

	devices = lattice_security_center_get_devices(self->security, NULL);
	if (self->ov_sel < 0 || self->ov_sel >= (gint)g_list_model_get_n_items(devices))
		return NULL;
	return g_list_model_get_item(devices, (guint)self->ov_sel);
}

/**
 * lattice_tui_verify_open:
 * @self: the backend
 *
 * Shows the pending verification (an incoming request), or under the
 * offline demo a demo verification of Alice's session.
 */
void
lattice_tui_verify_open(
	LatticeTuiBackend *self
){
	lattice_tui_security_follow(self);
	/* never a finished one (finding #9: V reopened a cancelled request
	 * while a new one waited): the newest verification still in progress */
	if (self->verify != NULL && lattice_verification_session_is_finished(self->verify))
		verify_drop(self);
	if (self->verify == NULL)
		self->verify = verify_newest(self);
	if (self->verify == NULL && self->security != NULL && lattice_app_get_demo(self->app))
		self->verify = lattice_security_center_verify_device(self->security, "@alice:lattice.demo", "ALICEPHONE",
		                                                     NULL);
	if (self->verify == NULL)
	{
		lattice_tui_set_status(self, "No verification is waiting");
		return;
	}
	/* once per session, however often V is pressed */
	g_signal_handlers_disconnect_by_func(self->verify, G_CALLBACK(lattice_tui_queue_redraw), self);
	g_signal_connect_swapped(self->verify, "notify::state", G_CALLBACK(lattice_tui_queue_redraw), self);
	self->verify_decimals = FALSE;
	lattice_tui_overlay_open(self, TUI_OVERLAY_VERIFY);
}

/*
 * lattice_tui_start_verify:
 *
 * Asks for a verification and shows it: @device_id of @user_id, or, with
 * @room_id and no device, @user_id by a request in that room.
 */
void
lattice_tui_start_verify(
	LatticeTuiBackend *self,
	const gchar       *room_id,
	const gchar       *user_id,
	const gchar       *device_id
){
	g_autoptr(GError) error = NULL;
	LatticeVerificationSession *session;

	lattice_tui_security_follow(self);
	if (self->security == NULL)
	{
		set_ov_status(self, "Sign in to verify somebody");
		return;
	}
	session = device_id != NULL ? lattice_security_center_verify_device(self->security, user_id, device_id, &error)
	                            : lattice_security_center_verify_user(self->security, room_id, user_id, &error);
	if (session == NULL)
	{
		set_ov_status(self, error->message);
		return;
	}
	/* one that waits is asked about after this one */
	if (self->verify != NULL && self->verify != session && !lattice_verification_session_is_finished(self->verify))
		self->verify_pending = TRUE;
	verify_drop(self);
	self->verify = session;
	g_signal_connect_swapped(self->verify, "notify::state", G_CALLBACK(lattice_tui_queue_redraw), self);
	self->verify_decimals = FALSE;
	lattice_tui_overlay_open(self, TUI_OVERLAY_VERIFY);
}

/**
 * lattice_tui_security_open:
 * @self: the backend
 *
 * Shows Security & Privacy (refreshing the session list once).
 */
void
lattice_tui_security_open(
	LatticeTuiBackend *self
){
	lattice_tui_security_follow(self);
	if (self->security == NULL)
	{
		lattice_tui_set_status(self, "Sign in to manage encryption");
		return;
	}
	lattice_tui_overlay_open(self, TUI_OVERLAY_SECURITY);
	self->sec_edit = TUI_SEC_EDIT_NONE;
	if (!lattice_app_get_demo(self->app))
		lattice_security_center_refresh_async(self->security, NULL, on_op, g_object_ref(self));
}

/**
 * lattice_tui_send_confirm_drop:
 * @self: the backend
 *
 * Forgets the "unverified sessions" question and what it would send.
 */
void
lattice_tui_send_confirm_drop(
	LatticeTuiBackend *self
){
	gpointer data = g_steal_pointer(&self->send_data);
	GDestroyNotify destroy = self->send_data_free;

	if (self->send_controller != NULL)
		g_clear_signal_handler(&self->send_changed_id, self->send_controller);
	g_clear_object(&self->send_controller);
	g_clear_pointer(&self->send_confirm, g_free);
	g_clear_pointer(&self->send_sessions, g_free);
	self->send_again = NULL;
	self->send_data_free = NULL;
	self->send_shown_at = 0;
	if (data != NULL && destroy != NULL)
		destroy(data);
}

/* The room's unverified sessions are others now: the question is too, and
 * a "y" on its way was for the one before. */
static void
on_send_unverified_changed(
	GObject    *controller,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self = user_data;
	const gchar *text = lattice_chat_controller_get_unverified(LATTICE_CHAT_CONTROLLER(controller));

	(void)pspec;
	if (text != NULL)
	{
		g_free(self->send_confirm);
		self->send_confirm = g_strdup(text);
		g_free(self->send_sessions);
		self->send_sessions = g_strdup(lattice_chat_controller_get_unverified_key(LATTICE_CHAT_CONTROLLER(controller)));
	}
	self->send_shown_at = g_get_monotonic_time();
	lattice_tui_queue_redraw(self);
}

/**
 * lattice_tui_send_confirm_ask:
 * @self: the backend
 * @controller: the room's (or thread's) controller that refused
 * @message: the library's %LATTICE_ERROR_NEEDS_CONFIRMATION message
 * @late: whether the refusal came by itself, some time after the key
 * @again: sends the very thing that was refused, once more
 * @data: (transfer full): what @again sends
 * @destroy: frees @data
 *
 * Asks before sending into a room with unverified sessions.  "y" accepts
 * the sessions the question names, in @controller's room, and calls
 * @again once.  When @late and the user is busy, only the status line
 * says that nothing was sent.
 */
void
lattice_tui_send_confirm_ask(
	LatticeTuiBackend     *self,
	LatticeChatController *controller,
	const gchar           *message,
	gboolean               late,
	TuiSendAgain           again,
	gpointer               data,
	GDestroyNotify         destroy
){
	/* the room's sessions as they are now (a held message is refused
	 * without its controller being asked) */
	if (lattice_chat_controller_get_unverified(controller) == NULL)
		g_signal_emit_by_name(controller, "check-trust");
	if (lattice_chat_controller_get_unverified(controller) == NULL ||
	    (late && (self->overlay != TUI_OVERLAY_NONE || !lattice_tui_can_interrupt(self))))
	{
		g_autofree gchar *text = g_strdup_printf("Not sent: %s", message);

		lattice_tui_set_status(self, text);
		/* its last message ("Sending ...") lies over the status line */
		if (self->minibuffer != NULL &&
		    lattice_minibuffer_get_state(self->minibuffer) != LATTICE_MINIBUFFER_PROMPT)
			lattice_minibuffer_message(self->minibuffer, text);
		if (destroy != NULL)
			destroy(data);
		return;
	}
	lattice_tui_send_confirm_drop(self);
	self->send_confirm = g_strdup(lattice_chat_controller_get_unverified(controller));
	self->send_sessions = g_strdup(lattice_chat_controller_get_unverified_key(controller));
	self->send_controller = g_object_ref(controller);
	self->send_changed_id = g_signal_connect(controller, "notify::unverified", G_CALLBACK(on_send_unverified_changed),
	                                         self);
	self->send_again = again;
	self->send_data = data;
	self->send_data_free = destroy;
	self->send_shown_at = late ? g_get_monotonic_time() : 0;
	lattice_tui_overlay_open(self, TUI_OVERLAY_SEND_CONFIRM);
}

/* ── drawing ─────────────────────────────────────────────────────────── */

static void
pair_row(
	gint         y,
	gint         x,
	gint         w,
	const gchar *label,
	const gchar *value,
	gshort       value_pair
){
	lattice_tui_draw_text(y, x, 16, label, A_BOLD, PAIR_POPUP);
	lattice_tui_draw_text(y, x + 16, w - 16, value != NULL ? value : "\xe2\x80\x94", A_NORMAL, value_pair);
}

static const gchar *
backup_text(
	LatticeSecurityCenter *security
){
	/* on, but nothing else than this session can open it */
	if (lattice_security_center_get_backup_key_storage(security) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED)
		return "\xe2\x9a\xa0 on, but its key is only on this session, not in your secret storage: K stores it";
	switch (lattice_security_center_get_key_backup(security))
	{
	case LATTICE_KEY_BACKUP_NONE: return "off";
	case LATTICE_KEY_BACKUP_UNTRUSTED: return "a backup exists but is not trusted";
	case LATTICE_KEY_BACKUP_TRUSTED_NO_KEY: return "on; restoring here needs your recovery key";
	case LATTICE_KEY_BACKUP_ENABLED: return "on: new keys are backed up, encrypted";
	case LATTICE_KEY_BACKUP_UNKNOWN:
	default: return "checking\xe2\x80\xa6";
	}
}

/*
 * restore_line:
 *
 * The running restore as one line of text: a 20-cell bar and the counts
 * once the total is known, "downloading" before.  Drawing only: every
 * number comes from LatticeSecurityCenter.
 */
static gchar *
restore_line(
	LatticeSecurityCenter *s
){
	GString *out;
	gdouble fraction;
	guint total;
	guint imported;
	guint failed;
	guint filled;
	guint i;

	fraction = lattice_security_center_get_restore_progress(s, &total, &imported, &failed);
	if (fraction < 0.0)
		return g_strdup("downloading the backup\xe2\x80\xa6  (C cancels)");
	out = g_string_new("[");
	filled = (guint)(fraction * 20.0 + 0.5);
	for (i = 0; i < 20; i++)
		g_string_append(out, i < filled ? "\xe2\x96\x88" : "\xc2\xb7");
	g_string_append_printf(out, "] %3u%%  %u of %u", (guint)(fraction * 100.0 + 0.5), imported + failed, total);
	if (failed > 0)
		g_string_append_printf(out, ", %u failed", failed);
	g_string_append(out, "  (C cancels)");
	return g_string_free(out, FALSE);
}

static void
draw_security(
	LatticeTuiBackend *self
){
	LatticeSecurityCenter *s = self->security;
	GListModel *devices;
	g_autofree gchar *summary = NULL;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	gint i;
	gint n;
	gint body;

	w = 100;
	h = self->rows - 2;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Security & Privacy");
	if (s == NULL)
		return;

	/* the recovery key, once */
	if (self->recovery_key != NULL)
	{
		const gchar *warning = lattice_security_center_get_recovery_warning(s);

		lattice_tui_draw_text(y + 3, x + 2, w - 4, "Your recovery key \xe2\x80\x94 shown only this once:", A_BOLD,
		                      PAIR_POPUP);
		/* on a narrow terminal it takes more lines: never cut */
		row = lattice_tui_draw_rows(y + 5, x + 4, w - 8, 4, self->recovery_key, A_BOLD, PAIR_ACCENT) + 1;
		row = lattice_tui_draw_rows(row, x + 2, w - 4, 4, "Write it down or store it in a password manager. Anyone with it "
		                "can read your messages; lattice keeps no copy.", A_NORMAL, PAIR_POPUP) + 1;
		/* a step after the key was made failed: what, beside the key */
		if (warning != NULL)
			(void)lattice_tui_draw_rows(row, x + 2, w - 4, MAX(1, y + h - 3 - row), warning, A_BOLD, PAIR_WARNING);
		lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "y I saved it (the key is wiped from memory)", A_BOLD,
		                      PAIR_WARNING);
		return;
	}

	summary = lattice_security_center_dup_summary(s);
	lattice_tui_draw_text(y + 2, x + 2, w - 4, summary, A_NORMAL,
	                      lattice_security_center_needs_verification(s) ? PAIR_WARNING : PAIR_POPUP_DIM);
	row = y + 4;
	pair_row(row++, x + 2, w - 4, "This session",
	         lattice_security_center_get_cross_signing(s) == LATTICE_CROSS_SIGNING_TRUSTED
	         ? "\xe2\x9c\x93 verified"
	         : lattice_security_center_get_cross_signing(s) == LATTICE_CROSS_SIGNING_UNTRUSTED
	           ? "\xe2\x9a\xa0 not verified: u recovery key, or verify from another session"
	           : lattice_security_center_get_cross_signing(s) == LATTICE_CROSS_SIGNING_NOT_SET_UP
	             ? "no identity yet: s sets up recovery" : "checking\xe2\x80\xa6",
	         lattice_security_center_get_cross_signing(s) == LATTICE_CROSS_SIGNING_TRUSTED ? PAIR_SUCCESS
	                                                                                        : PAIR_WARNING);
	pair_row(row++, x + 2, w - 4, "Session id", lattice_security_center_get_device_id(s), PAIR_POPUP);
	pair_row(row++, x + 2, w - 4, "Fingerprint", lattice_security_center_get_fingerprint(s), PAIR_POPUP_DIM);
	pair_row(row++, x + 2, w - 4, "Recovery", lattice_security_center_get_has_secret_storage(s)
	         ? "set up (X resets it)" : "not set up (s sets it up)", PAIR_POPUP);
	pair_row(row++, x + 2, w - 4, "Key backup", backup_text(s),
	         lattice_security_center_get_backup_key_storage(s) == LATTICE_BACKUP_KEY_STORAGE_NOT_STORED
	         ? PAIR_WARNING : PAIR_POPUP);
	if (lattice_security_center_is_restoring(s))
	{
		g_autofree gchar *line = restore_line(s);

		pair_row(row++, x + 2, w - 4, "Restoring", line, PAIR_ACCENT);
	}
	{
		g_autofree gchar *offline = lattice_security_center_dup_dehydrated_summary(s);
		LatticeDehydratedState state = lattice_security_center_get_dehydrated_state(s);

		pair_row(row++, x + 2, w - 4, "Offline keys", offline,
		         state == LATTICE_DEHYDRATED_ACTIVE ? PAIR_SUCCESS
		         : (state == LATTICE_DEHYDRATED_NEEDS_KEY || state == LATTICE_DEHYDRATED_FAILED) ? PAIR_WARNING
		         : PAIR_POPUP);
	}
	row++;

	/* the sessions */
	devices = lattice_security_center_get_devices(s, NULL);
	n = (gint)g_list_model_get_n_items(devices);
	{
		g_autofree gchar *header = g_strdup_printf("Sessions (%d)", n);

		lattice_tui_draw_text(row++, x + 2, w - 4, header, A_BOLD | A_UNDERLINE, PAIR_POPUP);
	}
	body = y + h - 4 - row;
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX(0, n - 1));
	if (self->ov_sel < self->ov_top)
		self->ov_top = self->ov_sel;
	if (body > 0 && self->ov_sel >= self->ov_top + body)
		self->ov_top = self->ov_sel - body + 1;
	for (i = 0; i < body && self->ov_top + i < n; i++)
	{
		g_autoptr(LatticeDevice) d = g_list_model_get_item(devices, (guint)(self->ov_top + i));
		g_autofree gchar *label = lattice_device_dup_label(d);
		g_autofree gchar *line = NULL;
		gboolean sel = (self->ov_top + i == self->ov_sel);

		line = g_strdup_printf("%s %s %s  %s%s", sel ? "\xe2\x96\xb6" : " ",
		                       lattice_device_get_verified(d) ? "\xe2\x9c\x93" : "\xe2\x9a\xa0", label,
		                       lattice_device_get_device_id(d),
		                       lattice_device_get_is_current(d) ? " \xc2\xb7 this session"
		                       : lattice_device_get_verified(d) ? " \xc2\xb7 verified" : " \xc2\xb7 not verified");
		lattice_tui_fill(row + i, x + 1, 1, w - 2, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		lattice_tui_draw_text(row + i, x + 2, w - 4, line, sel ? A_BOLD : A_NORMAL,
		                      sel ? PAIR_POPUP_SEL : (lattice_device_get_verified(d) ? PAIR_POPUP : PAIR_WARNING));
	}

	/* the editor, a question, or feedback; then the keys */
	if (self->ov_editing)
	{
		const gchar *label;
		g_autoptr(GString) shown = g_string_new(NULL);
		gboolean masked;
		glong len;
		glong k;

		masked = (self->sec_edit != TUI_SEC_EDIT_RENAME && self->sec_edit != TUI_SEC_EDIT_FINGERPRINT);
		label = (self->sec_edit == TUI_SEC_EDIT_RECOVERY_KEY) ? "Recovery key:"
		        : (self->sec_edit == TUI_SEC_EDIT_PASSPHRASE) ? "Passphrase:"
		        : (self->sec_edit == TUI_SEC_EDIT_SETUP_PASSPHRASE) ? "Passphrase (optional, Enter):"
		        : (self->sec_edit == TUI_SEC_EDIT_FINGERPRINT) ? "Its fingerprint:" : "New name:";
		len = g_utf8_strlen(self->ov_edit->str, -1);
		if (masked)
			for (k = 0; k < len; k++)
				g_string_append(shown, "\xe2\x80\xa2");
		else
			g_string_assign(shown, self->ov_edit->str);
		g_string_append_c(shown, '_');
		lattice_tui_draw_text(y + h - 3, x + 2, 30, label, A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 32, 1, w - 34, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 33, w - 36, shown->str, A_NORMAL, PAIR_COMPOSER);
	}
	else if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	else if (lattice_security_center_is_restoring(s) && lattice_security_center_get_status_text(s) != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, lattice_security_center_get_status_text(s), A_NORMAL,
		                      PAIR_POPUP);
	else if (self->ov_status != NULL || lattice_security_center_get_status_text(s) != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status != NULL ? self->ov_status
		                      : lattice_security_center_get_status_text(s), A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, self->ov_editing ? "Enter confirm \xc2\xb7 Esc cancel"
	                      : "j/k \xc2\xb7 v verify \xc2\xb7 f fingerprint \xc2\xb7 B block \xc2\xb7 n rename \xc2\xb7 d sign out \xc2\xb7 u/p key/passphrase "
	                        "\xc2\xb7 R restore \xc2\xb7 b/K backup \xc2\xb7 s/X recovery \xc2\xb7 o offline \xc2\xb7 L link device "
	                        "\xc2\xb7 M account \xc2\xb7 Esc", A_NORMAL, PAIR_POPUP_DIM);
}

static void
draw_verify(
	LatticeTuiBackend *self
){
	LatticeVerificationSession *v = self->verify;
	g_autofree gchar *status = NULL;
	g_autoptr(GPtrArray) wrapped = NULL;
	g_autoptr(GPtrArray) segs = NULL;
	const gchar *keys;
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	guint i;

	w = 92;
	h = 18;
	lattice_tui_draw_box(self, &y, &x, &h, &w, v != NULL ? lattice_verification_session_get_title(v) : "Verify");
	if (v == NULL)
		return;
	status = lattice_verification_session_dup_status_text(v);
	segs = g_ptr_array_new();
	{
		TuiSeg *seg = g_new0(TuiSeg, 1);

		seg->text = g_strdup(status);
		seg->attr = A_NORMAL;
		seg->pair = PAIR_POPUP;
		g_ptr_array_add(segs, seg);
	}
	wrapped = g_ptr_array_new_with_free_func(lattice_tui_line_free);
	lattice_tui_wrap(wrapped, segs, w - 4, 0, 0);
	g_free(((TuiSeg *)segs->pdata[0])->text);
	g_free(segs->pdata[0]);
	row = y + 3;
	for (i = 0; i < wrapped->len && i < 3; i++)
		lattice_tui_draw_line(g_ptr_array_index(wrapped, i), row++, x + 2, w - 4);
	row++;

	switch (lattice_verification_session_get_state(v))
	{
	case LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED:
		if (self->verify_decimals)
		{
			guint a;
			guint b;
			guint c;

			if (lattice_verification_session_get_decimals(v, &a, &b, &c))
			{
				g_autofree gchar *numbers = g_strdup_printf("%u    %u    %u", a, b, c);

				lattice_tui_draw_text(row + 1, x + (w - 20) / 2, 22, numbers, A_BOLD, PAIR_ACCENT);
			}
		}
		else
		{
			g_auto(GStrv) emoji = lattice_verification_session_get_emoji(v);
			g_auto(GStrv) names = lattice_verification_session_get_emoji_names(v);
			gint cell = (w - 4) / 7;

			/* seven columns: the emoji, its name under it */
			for (i = 0; emoji != NULL && names != NULL && emoji[i] != NULL && names[i] != NULL && i < 7; i++)
			{
				gint cx = x + 2 + (gint)i * cell;
				gint ew = lattice_tui_text_width(emoji[i]);
				gint nw = MIN(lattice_tui_text_width(names[i]), cell - 1);

				lattice_tui_draw_text(row + 1, cx + (cell - ew) / 2, cell, emoji[i], A_NORMAL, PAIR_POPUP);
				lattice_tui_draw_text(row + 3, cx + (cell - nw) / 2, cell - 1, names[i], A_BOLD, PAIR_POPUP);
			}
		}
		keys = "y they match \xc2\xb7 n they don't match \xc2\xb7 # numbers/emoji \xc2\xb7 Esc cancel";
		break;
	case LATTICE_VERIFICATION_STATE_REQUESTED:
		keys = lattice_verification_session_get_incoming(v) ? "a accept \xc2\xb7 Esc decline" : "Esc cancel";
		break;
	case LATTICE_VERIFICATION_STATE_READY:
		if (lattice_verification_session_can_scan_qr(v) && lattice_qr_can_decode())
			keys = "s compare emoji \xc2\xb7 f scan their QR code from an image file \xc2\xb7 Esc cancel";
		else
			keys = "s compare emoji \xc2\xb7 Esc cancel";
		break;
	case LATTICE_VERIFICATION_STATE_RECIPROCATED:
		keys = "y it scanned \xc2\xb7 n it did not";
		break;
	case LATTICE_VERIFICATION_STATE_DONE:
	case LATTICE_VERIFICATION_STATE_CANCELLED:
		keys = "Esc close";
		break;
	case LATTICE_VERIFICATION_STATE_STARTED:
	case LATTICE_VERIFICATION_STATE_CONFIRMED:
	default:
		keys = "waiting\xe2\x80\xa6 \xc2\xb7 Esc cancel";
		break;
	}
	/* the image path being typed, or what became of the last scan */
	if (self->ov_editing && self->sec_edit == TUI_SEC_EDIT_QR_PATH)
	{
		g_autofree gchar *shown = g_strdup_printf("%s_", self->ov_edit->str);

		lattice_tui_draw_text(y + h - 3, x + 2, 12, "Image file:", A_BOLD, PAIR_POPUP);
		lattice_tui_fill(y + h - 3, x + 14, 1, w - 16, PAIR_COMPOSER);
		lattice_tui_draw_text(y + h - 3, x + 15, w - 18, shown, A_NORMAL, PAIR_COMPOSER);
		keys = "Enter scan \xc2\xb7 Esc back";
	}
	else if (self->ov_status != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_status, A_NORMAL, PAIR_WARNING);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, keys, A_NORMAL, PAIR_POPUP_DIM);
}

static void
draw_send_confirm(
	LatticeTuiBackend *self
){
	const gchar *text = self->send_confirm != NULL ? self->send_confirm : "";
	gint y;
	gint x;
	gint h;
	gint w;

	w = 72;
	h = MAX(10, lattice_tui_count_rows(text, MIN(w, self->cols - 2) - 4) + 6);
	lattice_tui_draw_box(self, &y, &x, &h, &w, "\xe2\x9a\xa0 Unverified sessions in this room");
	(void)lattice_tui_draw_rows(y + 3, x + 2, w - 4, h - 6, text, A_NORMAL, PAIR_POPUP);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "y send anyway \xc2\xb7 v who, and verify \xc2\xb7 Esc cancel",
	                      A_BOLD, PAIR_WARNING);
}

/**
 * lattice_tui_security_draw:
 * @self: the backend
 *
 * Draws whichever of the three overlays is up.
 */
void
lattice_tui_security_draw(
	LatticeTuiBackend *self
){
	switch (self->overlay)
	{
	case TUI_OVERLAY_SECURITY:
		draw_security(self);
		break;
	case TUI_OVERLAY_VERIFY:
		draw_verify(self);
		break;
	case TUI_OVERLAY_SEND_CONFIRM:
		draw_send_confirm(self);
		break;
	default:
		break;
	}
}

/* ── keys ────────────────────────────────────────────────────────────── */

static void
security_edit_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (!function_key && ch == 27)
	{
		edit_done(self);
		return;
	}
	if (!is_enter(ch, function_key))
	{
		lattice_tui_field_key(self->ov_edit, ch, function_key, EDIT_MAX);
		return;
	}
	switch (self->sec_edit)
	{
	case TUI_SEC_EDIT_RECOVERY_KEY:
	case TUI_SEC_EDIT_PASSPHRASE:
		if (self->ov_edit->len > 0)
		{
			set_ov_status(self, "Unlocking\xe2\x80\xa6");
			lattice_security_center_unlock_async(self->security, self->ov_edit->str,
			                                     self->sec_edit == TUI_SEC_EDIT_PASSPHRASE, NULL, on_op,
			                                     g_object_ref(self));
		}
		break;
	case TUI_SEC_EDIT_SETUP_PASSPHRASE:
		set_ov_status(self, "Setting up recovery\xe2\x80\xa6");
		lattice_security_center_setup_recovery_async(self->security, self->ov_edit->len > 0 ? self->ov_edit->str
		                                                                                    : NULL,
		                                             self->sec_reset, NULL, on_setup, g_object_ref(self));
		break;
	case TUI_SEC_EDIT_RENAME:
		if (self->sec_device != NULL)
			lattice_security_center_rename_device_async(self->security, self->sec_device, self->ov_edit->str, NULL,
			                                            on_op, g_object_ref(self));
		break;
	case TUI_SEC_EDIT_FINGERPRINT:
	{
		g_autoptr(GError) error = NULL;

		/* only an exact match verifies, on this device only */
		if (self->sec_device == NULL ||
		    !lattice_security_center_verify_device_manually(self->security,
		                                                    lattice_security_center_get_user_id(self->security),
		                                                    self->sec_device, self->ov_edit->str, &error))
			set_ov_status(self, error != NULL ? error->message : "no session selected");
		else
			set_ov_status(self, "Verified on this device");
		break;
	}
	case TUI_SEC_EDIT_NONE:
	default:
		break;
	}
	edit_done(self);
}

static void
security_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	g_autoptr(LatticeDevice) device = NULL;

	/* the shown recovery key: only "saved" dismisses it */
	if (self->recovery_key != NULL)
	{
		if (g_get_monotonic_time() - self->recovery_shown_at < TUI_GRACE_USEC)
			return;
		if (!function_key && (ch == 'y' || ch == 'Y'))
		{
			lattice_secret_free(g_steal_pointer(&self->recovery_key));
			set_ov_status(self, lattice_security_center_get_recovery_warning(self->security) != NULL
			                    ? lattice_security_center_get_recovery_warning(self->security)
			                    : "Recovery is set up");
		}
		return;
	}
	if (self->ov_editing)
	{
		security_edit_key(self, ch, function_key);
		return;
	}
	/* a pending y/n */
	if (self->ov_confirm != NULL)
	{
		/* stopping offline keys: y keeps the key, f forgets it too */
		if (!function_key && g_str_has_prefix(self->ov_confirm, "Stop receiving"))
		{
			g_autoptr(GError) error = NULL;

			if (ch == 'y' || ch == 'Y')
			{
				if (!lattice_config_set_boolean(lattice_app_get_config(self->app), "security.dehydrated_device",
				                                FALSE, &error))
					set_ov_status(self, error->message);
			}
			else if (ch == 'f' || ch == 'F')
				lattice_security_center_delete_dehydrated_async(self->security, TRUE, NULL, on_op,
				                                                g_object_ref(self));
			g_clear_pointer(&self->ov_confirm, g_free);
			return;
		}
		if (!function_key && (ch == 'y' || ch == 'Y'))
		{
			if (g_str_has_prefix(self->ov_confirm, "Reset"))
			{
				self->sec_reset = TRUE;
				start_edit(self, TUI_SEC_EDIT_SETUP_PASSPHRASE, NULL);
			}
			else if (g_str_has_prefix(self->ov_confirm, "Keep receiving"))
			{
				g_autoptr(GError) error = NULL;

				if (!lattice_config_set_boolean(lattice_app_get_config(self->app), "security.dehydrated_device",
				                                TRUE, &error))
					set_ov_status(self, error->message);
			}
			else if (self->sec_device != NULL)
				lattice_security_center_delete_device_async(self->security, self->sec_device, NULL, on_op,
				                                            g_object_ref(self));
		}
		g_clear_pointer(&self->ov_confirm, g_free);
		return;
	}
	if (function_key)
	{
		if (ch == KEY_DOWN)
			self->ov_sel++;
		else if (ch == KEY_UP)
			self->ov_sel = MAX(0, self->ov_sel - 1);
		return;
	}
	device = selected_device(self);
	switch (ch)
	{
	case 27:
	case 'q':
		lattice_tui_overlay_close(self);
		break;
	case 'j':
		self->ov_sel++;
		break;
	case 'k':
		self->ov_sel = MAX(0, self->ov_sel - 1);
		break;
	case 'u':
		start_edit(self, TUI_SEC_EDIT_RECOVERY_KEY, NULL);
		break;
	case 'p':
		start_edit(self, TUI_SEC_EDIT_PASSPHRASE, NULL);
		break;
	case 's':
		self->sec_reset = FALSE;
		start_edit(self, TUI_SEC_EDIT_SETUP_PASSPHRASE, NULL);
		break;
	case 'X':
		self->ov_confirm = g_strdup("Reset your identity? Everyone who verified you must verify you again (y/n)");
		break;
	case 'R':
		set_ov_status(self, "Restoring keys from backup\xe2\x80\xa6");
		lattice_security_center_restore_backup_async(self->security, NULL, NULL, on_op, g_object_ref(self));
		break;
	case 'C':
		if (!lattice_security_center_cancel_restore(self->security))
			set_ov_status(self, "No restore is running");
		break;
	case 'b':
		lattice_security_center_enable_backup_async(self->security, NULL, on_op, g_object_ref(self));
		break;
	case 'K':
		/* it asks for the recovery key when the storage is not open here */
		set_ov_status(self, "Storing the backup's key in your secret storage\xe2\x80\xa6");
		lattice_security_center_store_backup_key_async(self->security, NULL, on_op, g_object_ref(self));
		break;
	case 'o':
	{
		LatticeConfig *config = lattice_app_get_config(self->app);
		gboolean on = lattice_config_get_boolean(config, "security.dehydrated_device");
		g_autoptr(GError) error = NULL;

		/* turning it on is a security change: ask first (y/n) */
		if (lattice_app_get_demo(self->app))
			set_ov_status(self, "The demo account is offline");
		else if (!on && lattice_config_needs_confirmation(config, "security.dehydrated_device", "true"))
			self->ov_confirm = g_strdup("Keep receiving keys while offline? An encrypted device is kept on your "
			                            "homeserver (y/n)");
		else if (on)
			self->ov_confirm = g_strdup("Stop receiving keys while offline? The device is deleted from your "
			                            "homeserver (y = keep its key, f = forget the key too, n = cancel)");
		else if (!lattice_config_set_boolean(config, "security.dehydrated_device", !on, &error))
			set_ov_status(self, error->message);
		break;
	}
	case 'L':
		lattice_tui_link_device_open(self);
		return;
	case 'M':
		lattice_tui_account_admin_open(self);
		return;
	case 'v':
		if (device != NULL && !lattice_device_get_is_current(device))
			lattice_tui_start_verify(self, NULL, lattice_device_get_user_id(device),
			                         lattice_device_get_device_id(device));
		break;
	case 'n':
		if (device != NULL)
		{
			g_autofree gchar *label = lattice_device_dup_label(device);

			g_free(self->sec_device);
			self->sec_device = g_strdup(lattice_device_get_device_id(device));
			start_edit(self, TUI_SEC_EDIT_RENAME, label);
		}
		break;
	case 'f':
		/* verify by fingerprint: type what the other session shows */
		if (device != NULL && !lattice_device_get_is_current(device))
		{
			g_free(self->sec_device);
			self->sec_device = g_strdup(lattice_device_get_device_id(device));
			start_edit(self, TUI_SEC_EDIT_FINGERPRINT, NULL);
		}
		break;
	case 'B':
		if (device != NULL && !lattice_device_get_is_current(device))
		{
			g_autoptr(GError) error = NULL;

			if (!lattice_security_center_block_device(self->security, lattice_device_get_user_id(device),
			                                          lattice_device_get_device_id(device),
			                                          !lattice_device_get_blocked(device), &error))
				set_ov_status(self, error->message);
			else
				set_ov_status(self, lattice_device_get_blocked(device) ? "Unblocked" : "Blocked: it gets no keys");
		}
		break;
	case 'd':
		if (device != NULL && !lattice_device_get_is_current(device))
		{
			g_free(self->sec_device);
			self->sec_device = g_strdup(lattice_device_get_device_id(device));
			self->ov_confirm = g_strdup_printf("Sign out %s? It loses access to your messages (y/n)",
			                                   lattice_device_get_device_id(device));
		}
		break;
	default:
		break;
	}
	lattice_tui_queue_redraw(self);
}

/*
 * scan_qr_file:
 *
 * Reads an image of the other side's QR code: liblattice checks the size
 * before reading, reads and decodes it on a worker thread, and the
 * payload goes to the session (wiped when dropped).
 */
typedef struct
{
	LatticeTuiBackend          *self;
	LatticeVerificationSession *v;
} ScanJob;

/* the code was read (off the UI thread): hand it to the session */
static void
on_scan_decoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	ScanJob *job = user_data;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	payload = lattice_qr_decode_finish(result, &error);
	if (payload == NULL || !lattice_verification_session_scan_qr(job->v, payload, &error))
		set_ov_status(job->self, error != NULL ? error->message : "The code could not be read");
	else
		set_ov_status(job->self, "Code scanned: waiting for the other side");
	g_object_unref(job->self);
	g_object_unref(job->v);
	g_free(job);
}

static void
scan_qr_file(
	LatticeTuiBackend          *self,
	LatticeVerificationSession *v,
	const gchar                *typed
){
	g_autofree gchar *path = NULL;
	ScanJob *job;

	if (typed == NULL || *typed == '\0')
		return;
	path = lattice_path_expand(typed);
	job = g_new0(ScanJob, 1);
	job->self = g_object_ref(self);
	job->v = g_object_ref(v);
	set_ov_status(self, "Reading the code\xe2\x80\xa6");
	lattice_qr_decode_file_async(path, NULL, on_scan_decoded, job);
}

static void
verify_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	LatticeVerificationSession *v = self->verify;
	g_autoptr(GError) error = NULL;
	LatticeVerificationState state;

	if (v == NULL)
		return;
	/* typing the path of a QR code image */
	if (self->ov_editing && self->sec_edit == TUI_SEC_EDIT_QR_PATH)
	{
		if (!function_key && ch == 27)
			edit_done(self);
		else if (is_enter(ch, function_key))
		{
			g_autofree gchar *path = g_strdup(self->ov_edit->str);

			edit_done(self);
			scan_qr_file(self, v, path);
		}
		else
			lattice_tui_field_key(self->ov_edit, ch, function_key, EDIT_MAX);
		lattice_tui_queue_redraw(self);
		return;
	}
	/* a prompt that opened by itself ignores keys for a moment */
	if (self->verify_shown_at != 0)
	{
		if (g_get_monotonic_time() - self->verify_shown_at < TUI_GRACE_USEC)
			return;
		self->verify_shown_at = 0;
	}
	if (function_key)
		return;
	state = lattice_verification_session_get_state(v);
	if (ch == 27 || ch == 'q')
	{
		lattice_verification_session_cancel(v);
		verify_drop(self);
		lattice_tui_overlay_close(self);
		return;
	}
	if (state == LATTICE_VERIFICATION_STATE_REQUESTED && ch == 'a')
		(void)lattice_verification_session_accept(v, &error);
	else if (state == LATTICE_VERIFICATION_STATE_READY && ch == 's')
		(void)lattice_verification_session_start_sas(v, &error);
	else if (state == LATTICE_VERIFICATION_STATE_READY && ch == 'f' &&
	         lattice_verification_session_can_scan_qr(v) && lattice_qr_can_decode())
		start_edit(self, TUI_SEC_EDIT_QR_PATH, NULL);
	else if (state == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED && ch == 'y')
		(void)lattice_verification_session_confirm(v, &error);
	else if (state == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED && ch == 'n')
		lattice_verification_session_mismatch(v);
	else if (state == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED && ch == '#')
		self->verify_decimals = !self->verify_decimals;
	else if (state == LATTICE_VERIFICATION_STATE_RECIPROCATED && ch == 'y')
		(void)lattice_verification_session_confirm_reciprocation(v, &error);
	else if (state == LATTICE_VERIFICATION_STATE_RECIPROCATED && ch == 'n')
		lattice_verification_session_cancel(v);
	if (error != NULL)
		lattice_tui_set_status(self, error->message);
	lattice_tui_queue_redraw(self);
}

static void
send_confirm_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (self->send_controller == NULL)
	{
		lattice_tui_overlay_close(self);
		return;
	}
	/* a question that came, or changed, by itself */
	if (self->send_shown_at != 0)
	{
		if (g_get_monotonic_time() - self->send_shown_at < TUI_GRACE_USEC)
			return;
		self->send_shown_at = 0;
	}
	if (function_key)
		return;
	if (ch == 'y' || ch == 'Y')
	{
		g_autoptr(LatticeChatController) controller = g_object_ref(self->send_controller);
		TuiSendAgain again = self->send_again;
		gpointer data = g_steal_pointer(&self->send_data);
		GDestroyNotify destroy = self->send_data_free;
		g_autofree gchar *sessions = g_steal_pointer(&self->send_sessions);

		/* used once, whatever comes of it */
		lattice_tui_send_confirm_drop(self);
		lattice_tui_overlay_close(self);
		(void)lattice_chat_controller_accept_unverified_seen(controller, sessions);
		again(self, controller, data);
		if (destroy != NULL)
			destroy(data);
	}
	else if (ch == 'v' || ch == 'V')
	{
		lattice_tui_send_confirm_drop(self);
		lattice_tui_room_members_open(self);
	}
	else if (ch == 27 || ch == 'n' || ch == 'q')
	{
		lattice_tui_send_confirm_drop(self);
		lattice_tui_overlay_close(self);
	}
}

/**
 * lattice_tui_security_key:
 * @self: the backend
 * @ch: the key
 * @function_key: whether @ch is a KEY_* code
 *
 * The keys of the three overlays.
 *
 * Returns: %TRUE if one of them is up
 */
gboolean
lattice_tui_security_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	switch (self->overlay)
	{
	case TUI_OVERLAY_SECURITY:
		if (self->security != NULL)
			security_key(self, ch, function_key);
		else
			lattice_tui_overlay_close(self);
		return TRUE;
	case TUI_OVERLAY_VERIFY:
		verify_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_SEND_CONFIRM:
		send_confirm_key(self, ch, function_key);
		return TRUE;
	default:
		return FALSE;
	}
}
