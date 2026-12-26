/* lattice-tui-account.c - accounts in the terminal frontend
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything about signing in, drawn in the terminal:
 *
 *   - LatticeTuiPrompt, the LatticeSecretPrompt liblattice asks for the
 *     `security.secret_backend: passphrase` passphrase through: a masked
 *     line (asked twice when the store is new), wiped after use;
 *   - LatticeTuiNotifier, the LatticeNotifier: a bell (with
 *     `notifications.sound`) and a status-line message;
 *   - the login screen: homeserver, then the ways it offers to sign in
 *     (lattice_account_manager_probe_async()), then a password form or a
 *     browser sign-in whose address is shown to open by hand (the
 *     library's loopback listener completes it);
 *   - the account switcher: every account with its state, switch, add,
 *     sign out;
 *   - the active account's signals: failures and typing to the status
 *     line, rooms joined by command opened once they appear.
 *
 * Presentation only: liblattice decides what a server offers, what is
 * valid and what is stored where.  Passwords and passphrases live in
 * GStrings that are overwritten as soon as they are handed over.
 */

#include "lattice-tui-private.h"

#include <string.h>

#define FIELD_MAX (512)

/* ── small helpers shared with lattice-tui-overlay.c ─────────────────── */

/*
 * lattice_tui_wipe_string:
 *
 * Overwrites @text (through a volatile pointer, so the compiler cannot
 * drop the stores) and empties it.  For passwords and passphrases.
 */
void
lattice_tui_wipe_string(
	GString *text
){
	volatile gchar *p;
	gsize i;

	if (text == NULL)
		return;
	p = (volatile gchar *)text->str;
	for (i = 0; i < text->allocated_len; i++)
		p[i] = 0;
	g_string_truncate(text, 0);
}

/*
 * lattice_tui_field_key:
 *
 * A one-line text field: printable characters append (up to @max_bytes),
 * Backspace removes the last character, Ctrl+U clears.
 *
 * Returns: %TRUE if the key edited the field
 */
gboolean
lattice_tui_field_key(
	GString  *field,
	wint_t    ch,
	gboolean  function_key,
	gsize     max_bytes
){
	if ((function_key && ch == KEY_BACKSPACE) || (!function_key && (ch == 127 || ch == 8)))
	{
		const gchar *prev = g_utf8_find_prev_char(field->str, field->str + field->len);

		g_string_truncate(field, prev != NULL ? (gsize)(prev - field->str) : 0);
		return TRUE;
	}
	if (!function_key && ch == 21)
	{
		lattice_tui_wipe_string(field);
		return TRUE;
	}
	if (!function_key && ch >= 32 && ch != 127 && g_unichar_validate((gunichar)ch) && field->len + 4 < max_bytes)
	{
		g_string_append_unichar(field, (gunichar)ch);
		return TRUE;
	}
	return FALSE;
}

/*
 * lattice_tui_draw_box:
 *
 * A centred popup of at most @w x @h (both adjusted to the screen) with
 * @title on its first row; returns where it went.
 */
void
lattice_tui_draw_box(
	LatticeTuiBackend *self,
	gint              *y,
	gint              *x,
	gint              *h,
	gint              *w,
	const gchar       *title
){
	*w = MAX(20, MIN(*w, self->cols - 2));
	*h = MAX(5, MIN(*h, self->rows - 2));
	*y = MAX(0, (self->rows - *h) / 2);
	*x = MAX(0, (self->cols - *w) / 2);
	lattice_tui_fill(*y, *x, *h, *w, PAIR_POPUP);
	lattice_tui_draw_text(*y + 1, *x + 2, *w - 4, title, A_BOLD, PAIR_POPUP);
}

static gboolean
is_enter(
	wint_t   ch,
	gboolean function_key
){
	return (function_key && ch == KEY_ENTER) || (!function_key && (ch == '\r' || ch == '\n'));
}

/* A field row: "Label  [value_]" with the focus highlighted. */
static void
draw_field(
	gint         y,
	gint         x,
	gint         w,
	const gchar *label,
	const gchar *value,
	gboolean     masked,
	gboolean     focused
){
	g_autoptr(GString) shown = g_string_new(NULL);
	glong n;
	glong i;

	lattice_tui_draw_text(y, x, 12, label, focused ? A_BOLD : A_NORMAL, PAIR_POPUP);
	if (masked)
	{
		n = g_utf8_strlen(value, -1);
		for (i = 0; i < n; i++)
			g_string_append(shown, "\xe2\x80\xa2");
	}
	else
		g_string_append(shown, value);
	if (focused)
		g_string_append_c(shown, '_');
	lattice_tui_fill(y, x + 12, 1, w - 12, focused ? PAIR_POPUP_SEL : PAIR_COMPOSER);
	{
		/* keep the end (the cursor) in view */
		gint avail = w - 13;
		const gchar *start = shown->str;

		while (lattice_tui_text_width(start) > avail && *start != '\0')
			start = g_utf8_next_char(start);
		lattice_tui_draw_text(y, x + 13, avail, start, A_NORMAL, focused ? PAIR_POPUP_SEL : PAIR_COMPOSER);
	}
}

/* Draws @text wrapped at @w columns from row @y, at most @max_rows rows. */
static gint
draw_wrapped(
	gint         y,
	gint         x,
	gint         w,
	gint         max_rows,
	const gchar *text,
	attr_t       attr,
	gshort       pair
){
	const gchar *p;
	gint rows;

	p = text;
	rows = 0;
	while (*p != '\0' && rows < max_rows)
	{
		const gchar *end = p;
		gint used = 0;
		g_autofree gchar *chunk = NULL;

		/* take whole characters while they fit */
		while (*end != '\0')
		{
			const gchar *next = g_utf8_next_char(end);
			g_autofree gchar *one = g_strndup(end, (gsize)(next - end));
			gint cw = MAX(lattice_tui_text_width(one), 0);

			if (used + cw > w)
				break;
			used += cw;
			end = next;
		}
		if (end == p)
			break;
		chunk = g_strndup(p, (gsize)(end - p));
		lattice_tui_draw_text(y + rows, x, w, chunk, attr, pair);
		rows++;
		p = end;
	}
	return rows;
}

/* ── LatticeTuiPrompt ────────────────────────────────────────────────── */

#define LATTICE_TYPE_TUI_PROMPT (lattice_tui_prompt_get_type ())
G_DECLARE_FINAL_TYPE(LatticeTuiPrompt, lattice_tui_prompt, LATTICE, TUI_PROMPT, GObject)

struct _LatticeTuiPrompt
{
	GObject            parent_instance;
	LatticeTuiBackend *backend;   /* weak */
};

static void lattice_tui_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeTuiPrompt, lattice_tui_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, lattice_tui_prompt_iface_init))

/*
 * prompt_ask_async:
 *
 * Opens the passphrase overlay; the GTask completes when the user
 * answers (lattice_tui_account_overlay_key) or cancels.
 */
static void
prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	LatticeTuiPrompt *self;
	LatticeTuiBackend *backend;
	GTask *task;

	self = LATTICE_TUI_PROMPT(prompt);
	backend = self->backend;
	task = g_task_new(prompt, cancellable, callback, user_data);
	if (backend == NULL || backend->pass_task != NULL)
	{
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_BUSY, "already asking");
		g_object_unref(task);
		return;
	}
	backend->pass_task = task;
	backend->pass_create = create;
	backend->pass_focus = 0;
	g_free(backend->pass_title);
	backend->pass_title = g_strdup(title != NULL ? title : "Unlock lattice");
	g_free(backend->pass_description);
	backend->pass_description = g_strdup(description);
	g_clear_pointer(&backend->pass_error, g_free);
	lattice_tui_wipe_string(backend->pass1);
	lattice_tui_wipe_string(backend->pass2);
	/* what it covers comes back when it is answered: the sign-in screen,
	 * the settings, the security page */
	backend->pass_covers = backend->overlay;
	backend->overlay = TUI_OVERLAY_PASSPHRASE;
	lattice_tui_queue_redraw(backend);
}

static gchar *
prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	(void)prompt;
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
lattice_tui_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = prompt_ask_async;
	iface->ask_passphrase_finish = prompt_ask_finish;
}

static void
lattice_tui_prompt_class_init(
	LatticeTuiPromptClass *klass
){
	(void)klass;
}

static void
lattice_tui_prompt_init(
	LatticeTuiPrompt *self
){
	(void)self;
}

/* Ends the passphrase prompt: @answer (taken) or a cancellation. */
static void
pass_finish(
	LatticeTuiBackend *self,
	gchar             *answer
){
	GTask *task;

	task = g_steal_pointer(&self->pass_task);
	lattice_tui_wipe_string(self->pass1);
	lattice_tui_wipe_string(self->pass2);
	if (self->overlay == TUI_OVERLAY_PASSPHRASE)
	{
		/* back to what asked.  Not to the sign-in screen that only fills
		 * the start-up: on_loaded() shows it if nobody is signed in */
		if (self->accounts_loading && self->pass_covers == TUI_OVERLAY_LOGIN &&
		    self->login_step == TUI_LOGIN_SERVER && !self->login_touched)
			self->pass_covers = TUI_OVERLAY_NONE;
		self->overlay = self->pass_covers;
		self->pass_covers = TUI_OVERLAY_NONE;
	}
	if (task == NULL)
	{
		lattice_secret_free(answer);
		return;
	}
	if (answer != NULL)
		g_task_return_pointer(task, answer, (GDestroyNotify)lattice_secret_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "no passphrase given");
	g_object_unref(task);
}

/* ── LatticeTuiNotifier ──────────────────────────────────────────────── */

#define LATTICE_TYPE_TUI_NOTIFIER (lattice_tui_notifier_get_type ())
G_DECLARE_FINAL_TYPE(LatticeTuiNotifier, lattice_tui_notifier, LATTICE, TUI_NOTIFIER, GObject)

struct _LatticeTuiNotifier
{
	GObject            parent_instance;
	LatticeTuiBackend *backend;   /* weak */
};

static void lattice_tui_notifier_iface_init(LatticeNotifierInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(LatticeTuiNotifier, lattice_tui_notifier, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_NOTIFIER, lattice_tui_notifier_iface_init))

/*
 * notifier_show:
 *
 * A bell and a status line.  The body is NULL unless the library allows
 * it (notifications.show_content); then the line says "New message".
 */
static gboolean
notifier_show(
	LatticeNotifier      *notifier,
	LatticeNotification  *notification,
	GError              **error
){
	LatticeTuiNotifier *self;
	const gchar *body;
	g_autofree gchar *line = NULL;

	(void)error;
	self = LATTICE_TUI_NOTIFIER(notifier);
	if (self->backend == NULL)
		return FALSE;
	if (lattice_notification_get_sound(notification))
		beep();
	body = lattice_notification_get_body(notification);
	line = g_strdup_printf("%s: %s", lattice_notification_get_title(notification),
	                       body != NULL ? body : "New message");
	lattice_tui_set_status(self->backend, line);
	return TRUE;
}

static void
lattice_tui_notifier_iface_init(
	LatticeNotifierInterface *iface
){
	iface->show = notifier_show;
}

static void
lattice_tui_notifier_class_init(
	LatticeTuiNotifierClass *klass
){
	(void)klass;
}

static void
lattice_tui_notifier_init(
	LatticeTuiNotifier *self
){
	(void)self;
}

/* ── the active account ──────────────────────────────────────────────── */

static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)account;
	lattice_tui_set_status(LATTICE_TUI_BACKEND(user_data), message);
}

static void
on_typing_changed(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeTuiBackend *self;

	(void)account;
	self = LATTICE_TUI_BACKEND(user_data);
	if (g_strcmp0(room_id, self->room_id) == 0)
		lattice_tui_queue_redraw(self);
}

/* A room asked for by /join, /createroom or /dm: open it once listed. */
static void
on_room_joined(
	LatticeAccount *account,
	const gchar    *room_id,
	gpointer        user_data
){
	LatticeTuiBackend *self;

	(void)account;
	self = LATTICE_TUI_BACKEND(user_data);
	if (lattice_room_list_model_lookup(self->rooms, room_id) != NULL)
	{
		lattice_tui_open_room(self, room_id);
		return;
	}
	g_free(self->pending_room);
	self->pending_room = g_strdup(room_id);
}

static void
on_account_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/*
 * Somebody is signed in while the sign-in screen, shown because there was
 * nobody, still asks who to be: the stored accounts were loaded, or
 * another client of the daemon signed in.  The account may come first and
 * be signed in a moment later, so this is asked at both.  Not once the
 * user has begun to answer.
 */
static void
leave_sign_in(
	LatticeTuiBackend *self
){
	if (!self->login_nobody || self->account == NULL || !lattice_account_get_signed_in(self->account))
		return;
	self->login_nobody = FALSE;
	if (self->login_step == TUI_LOGIN_SERVER && self->login_account == NULL && !self->login_touched)
		lattice_tui_overlay_dismiss(self, TUI_OVERLAY_LOGIN);
}

static void
on_signed_in(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	leave_sign_in(LATTICE_TUI_BACKEND(user_data));
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

/* Follows the active account's signals. */
static void
watch_active_account(
	LatticeTuiBackend *self
){
	LatticeAccount *active;

	active = lattice_app_get_active_account(self->app);
	if (active == self->account)
		return;
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_data(self->account, self);
	g_set_object(&self->account, active);
	if (active == NULL)
		return;
	g_signal_connect(active, "action-failed", G_CALLBACK(on_action_failed), self);
	g_signal_connect(active, "typing-changed", G_CALLBACK(on_typing_changed), self);
	g_signal_connect(active, "room-joined", G_CALLBACK(on_room_joined), self);
	g_signal_connect(active, "notify::error", G_CALLBACK(on_account_notify), self);
	g_signal_connect(active, "notify::signed-in", G_CALLBACK(on_signed_in), self);
	g_signal_connect(active, "notify::display-name", G_CALLBACK(on_account_notify), self);
}

static void
on_active_account(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeTuiBackend *self = LATTICE_TUI_BACKEND(user_data);
	gboolean had_none = self->account == NULL;

	(void)object;
	(void)pspec;
	watch_active_account(self);
	if (had_none)
		self->login_nobody = TRUE;
	leave_sign_in(self);
	lattice_tui_queue_redraw(self);
}

static void
on_app_rooms_changed(
	LatticeApp *app,
	gpointer    user_data
){
	(void)app;
	lattice_tui_rebind_rooms(LATTICE_TUI_BACKEND(user_data));
}

static void
on_sync_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	(void)object;
	(void)pspec;
	lattice_tui_queue_redraw(LATTICE_TUI_BACKEND(user_data));
}

static void
on_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	if (!lattice_account_manager_load_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		/* a wrong passphrase may be tried again */
		if (g_error_matches(error, LATTICE_ERROR, LATTICE_ERROR_DENIED))
		{
			/* our reference passes on to the retry */
			lattice_tui_set_status(self, "wrong passphrase");
			lattice_account_manager_load_async(LATTICE_ACCOUNT_MANAGER(source), NULL, on_loaded, self);
			return;
		}
		lattice_tui_set_status(self, error->message);
	}
	self->accounts_loading = FALSE;
	if (self->app == NULL)
	{
		g_object_unref(self);
		return;
	}
	watch_active_account(self);
	leave_sign_in(self);
	/* nothing signed in (none stored, or the session is gone): sign in */
	if (self->overlay == TUI_OVERLAY_NONE &&
	    (lattice_app_get_active_account(self->app) == NULL ||
	     !lattice_account_get_signed_in(lattice_app_get_active_account(self->app))))
	{
		lattice_tui_login_open(self);
		self->login_nobody = TRUE;
	}
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

/*
 * lattice_tui_accounts_start:
 *
 * Outside the demo: install the prompt and the notifier, follow the
 * active account and the room list, and load the stored accounts.  The
 * login screen opens when nothing is signed in.
 */
void
lattice_tui_accounts_start(
	LatticeTuiBackend *self
){
	LatticeAccountManager *manager;
	LatticeTuiPrompt *prompt;
	LatticeTuiNotifier *notifier;

	g_signal_connect(self->app, "rooms-changed", G_CALLBACK(on_app_rooms_changed), self);
	g_signal_connect(self->app, "notify::active-account", G_CALLBACK(on_active_account), self);
	g_signal_connect(self->app, "notify::sync-state", G_CALLBACK(on_sync_state), self);
	g_signal_connect(self->app, "notify::sync-status", G_CALLBACK(on_sync_state), self);
	if (lattice_app_get_demo(self->app))
		return;

	manager = lattice_app_get_accounts(self->app);
	prompt = g_object_new(LATTICE_TYPE_TUI_PROMPT, NULL);
	prompt->backend = self;
	notifier = g_object_new(LATTICE_TYPE_TUI_NOTIFIER, NULL);
	notifier->backend = self;
	self->prompt = G_OBJECT(prompt);
	self->notifier = G_OBJECT(notifier);
	lattice_account_manager_set_secret_prompt(manager, LATTICE_SECRET_PROMPT(prompt));
	lattice_app_set_notifier(self->app, LATTICE_NOTIFIER(notifier));

	/* drawn at once, so the screen never starts empty */
	lattice_tui_login_open(self);
	self->login_nobody = TRUE;
	self->accounts_loading = TRUE;
	lattice_account_manager_load_async(manager, NULL, on_loaded, g_object_ref(self));
}

/* Undoes lattice_tui_accounts_start() before the frontend goes away. */
void
lattice_tui_accounts_stop(
	LatticeTuiBackend *self
){
	if (self->app == NULL)
		return;
	g_signal_handlers_disconnect_by_data(self->app, self);
	if (self->account != NULL)
		g_signal_handlers_disconnect_by_data(self->account, self);
	g_clear_object(&self->account);
	if (self->login_cancel != NULL)
		g_cancellable_cancel(self->login_cancel);
	if (self->login_account != NULL)
		g_signal_handlers_disconnect_by_data(self->login_account, self);
	if (self->dir_cancel != NULL)
		g_cancellable_cancel(self->dir_cancel);
	pass_finish(self, NULL);
	if (self->prompt != NULL)
	{
		LATTICE_TUI_PROMPT(self->prompt)->backend = NULL;
		lattice_account_manager_set_secret_prompt(lattice_app_get_accounts(self->app), NULL);
	}
	if (self->notifier != NULL)
	{
		LATTICE_TUI_NOTIFIER(self->notifier)->backend = NULL;
		lattice_app_set_notifier(self->app, NULL);
	}
	g_clear_object(&self->prompt);
	g_clear_object(&self->notifier);
}

/* ── the login screen ────────────────────────────────────────────────── */

/* The ways to sign in the probed server offers, in a fixed order. */
static guint
login_methods(
	LatticeTuiBackend *self,
	const gchar      **out
){
	guint n;

	n = 0;
	if (self->login_hs == NULL)
		return 0;
	if (lattice_homeserver_supports_password(self->login_hs))
		out[n++] = "password";
	if (lattice_homeserver_supports_sso(self->login_hs))
		out[n++] = "sso";
	if (lattice_homeserver_supports_oidc(self->login_hs))
		out[n++] = "oidc";
	if (lattice_homeserver_supports_qr_login(self->login_hs))
		out[n++] = "qr";
	return n;
}

static const gchar *
method_label(
	const gchar *method
){
	if (g_strcmp0(method, "password") == 0)
		return "Password";
	if (g_strcmp0(method, "sso") == 0)
		return "Single sign-on (in a browser)";
	if (g_strcmp0(method, "qr") == 0)
		return "A QR code from a device that is already signed in";
	return "OAuth 2.0 / OIDC (in a browser)";
}

static void
login_set_error(
	LatticeTuiBackend *self,
	const gchar       *message
){
	g_free(self->login_error);
	self->login_error = g_strdup(message);
	lattice_tui_queue_redraw(self);
}

/*
 * lattice_tui_login_open:
 *
 * Shows the login screen at its first step (the homeserver), keeping
 * what was typed before.
 */
void
lattice_tui_login_open(
	LatticeTuiBackend *self
){
	if (lattice_app_get_demo(self->app))
	{
		lattice_tui_set_status(self, "the offline demo has no accounts to add");
		return;
	}
	lattice_tui_overlay_open(self, TUI_OVERLAY_LOGIN);
	self->login_step = TUI_LOGIN_SERVER;
	self->login_focus = 0;
	/* asked for by the user: leave_sign_in() is only for the one that
	 * opened by itself (its callers say so after this) */
	self->login_nobody = FALSE;
	self->login_touched = FALSE;
	g_clear_pointer(&self->login_error, g_free);
	g_clear_pointer(&self->login_uri, g_free);
	if (self->login_server->len == 0)
		g_string_assign(self->login_server, "matrix.org");
	lattice_tui_queue_redraw(self);
}

static void
on_probed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;
	LatticeHomeserver *hs;
	const gchar *methods[4];
	guint n;

	self = LATTICE_TUI_BACKEND(user_data);
	hs = lattice_account_manager_probe_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error);
	if (self->app == NULL || self->login_step != TUI_LOGIN_PROBING)
	{
		g_clear_object(&hs);
		g_object_unref(self);
		return;
	}
	if (hs == NULL)
	{
		self->login_step = TUI_LOGIN_SERVER;
		login_set_error(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
		g_object_unref(self);
		return;
	}
	g_clear_object(&self->login_hs);
	self->login_hs = hs;
	n = login_methods(self, methods);
	self->login_focus = 0;
	if (n == 0)
	{
		self->login_step = TUI_LOGIN_SERVER;
		login_set_error(self, "this server offers no way of signing in that lattice supports");
	}
	else if (n == 1 && g_strcmp0(methods[0], "password") == 0)
		self->login_step = TUI_LOGIN_PASSWORD;
	else
		self->login_step = TUI_LOGIN_METHOD;
	lattice_tui_queue_redraw(self);
	g_object_unref(self);
}

static void
login_probe(
	LatticeTuiBackend *self
){
	g_clear_pointer(&self->login_error, g_free);
	g_clear_object(&self->login_cancel);
	self->login_cancel = g_cancellable_new();
	self->login_step = TUI_LOGIN_PROBING;
	lattice_account_manager_probe_async(lattice_app_get_accounts(self->app), self->login_server->str,
	                                    self->login_cancel, on_probed, g_object_ref(self));
}

static void
on_open_uri(
	LatticeAccount *account,
	const gchar    *uri,
	gpointer        user_data
){
	LatticeTuiBackend *self;

	(void)account;
	self = LATTICE_TUI_BACKEND(user_data);
	g_free(self->login_uri);
	self->login_uri = g_strdup(uri);
	self->login_step = TUI_LOGIN_BROWSER;
	lattice_tui_queue_redraw(self);
}

/* The step a failed or cancelled sign-in returns to. */
static TuiLoginStep
login_back_step(
	LatticeTuiBackend *self
){
	const gchar *methods[4];

	return (login_methods(self, methods) > 1) ? TUI_LOGIN_METHOD : TUI_LOGIN_PASSWORD;
}

static void
on_logged_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	self = LATTICE_TUI_BACKEND(user_data);
	ok = lattice_account_login_finish(LATTICE_ACCOUNT(source), result, &error);
	/* only the sign-in's own handler: the account is the active one by
	 * now, and watch_active_account() listens to it with the same data */
	g_signal_handlers_disconnect_by_func(source, on_open_uri, self);
	if (self->app == NULL)
	{
		g_object_unref(self);
		return;
	}
	g_clear_object(&self->login_account);
	g_clear_pointer(&self->login_uri, g_free);
	if (!ok)
	{
		self->login_step = login_back_step(self);
		login_set_error(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ? NULL : error->message);
		g_object_unref(self);
		return;
	}
	lattice_tui_overlay_dismiss(self, TUI_OVERLAY_LOGIN);
	lattice_tui_wipe_string(self->login_pass);
	{
		g_autofree gchar *label = lattice_account_get_label(LATTICE_ACCOUNT(source));
		g_autofree gchar *line = g_strdup_printf("signed in as %s", label);

		lattice_tui_set_status(self, line);
	}
	g_object_unref(self);
}

typedef struct
{
	LatticeTuiBackend *self;
	gchar             *method;
} LoginStart;

/*
 * on_unlocked_for_login:
 *
 * The secret store is open (the passphrase may have been asked): make
 * the account and run the chosen sign-in.  The password is handed over
 * and wiped here.
 */
static void
on_unlocked_for_login(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LoginStart *start;
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;
	LatticeAccount *account;

	start = user_data;
	self = start->self;
	if (self->app == NULL)
		goto out;
	if (!lattice_account_manager_unlock_finish(LATTICE_ACCOUNT_MANAGER(source), result, &error))
	{
		self->login_step = login_back_step(self);
		login_set_error(self, error->message);
		goto out;
	}
	account = lattice_account_manager_new_account(LATTICE_ACCOUNT_MANAGER(source),
	                                              lattice_homeserver_get_base_url(self->login_hs), &error);
	if (account == NULL)
	{
		self->login_step = login_back_step(self);
		login_set_error(self, error->message);
		goto out;
	}
	g_clear_object(&self->login_account);
	self->login_account = account;
	g_signal_connect(account, "open-uri", G_CALLBACK(on_open_uri), self);
	self->login_step = TUI_LOGIN_BUSY;
	if (g_strcmp0(start->method, "password") == 0)
	{
		lattice_account_login_password_async(account, self->login_user->str, self->login_pass->str,
		                                     self->login_cancel, on_logged_in, g_object_ref(self));
		lattice_tui_wipe_string(self->login_pass);
	}
	else if (g_strcmp0(start->method, "sso") == 0)
		lattice_account_login_sso_async(account, NULL, self->login_cancel, on_logged_in, g_object_ref(self));
	else
		lattice_account_login_oidc_async(account, self->login_cancel, on_logged_in, g_object_ref(self));
	lattice_tui_queue_redraw(self);

out:
	g_object_unref(start->self);
	g_free(start->method);
	g_free(start);
}

static void
login_start(
	LatticeTuiBackend *self,
	const gchar       *method
){
	LoginStart *start;

	g_clear_pointer(&self->login_error, g_free);
	g_clear_object(&self->login_cancel);
	self->login_cancel = g_cancellable_new();
	self->login_step = TUI_LOGIN_BUSY;
	start = g_new0(LoginStart, 1);
	start->self = g_object_ref(self);
	start->method = g_strdup(method);
	lattice_account_manager_unlock_async(lattice_app_get_accounts(self->app), self->login_cancel,
	                                     on_unlocked_for_login, start);
}

static void
draw_login(
	LatticeTuiBackend *self
){
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;

	w = 76;
	h = 18;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "lattice \xe2\x80\x94 sign in to Matrix");
	row = y + 3;
	switch (self->login_step)
	{
	case TUI_LOGIN_SERVER:
	case TUI_LOGIN_PROBING:
		lattice_tui_draw_text(row++, x + 2, w - 4, "Your homeserver: a server name, a user id or an https:// address.",
		                      A_NORMAL, PAIR_POPUP_DIM);
		row++;
		draw_field(row++, x + 2, w - 4, "Homeserver", self->login_server->str, FALSE,
		           self->login_step == TUI_LOGIN_SERVER);
		row++;
		if (self->login_step == TUI_LOGIN_PROBING)
			lattice_tui_draw_text(row, x + 2, w - 4, "Asking the server how to sign in\xe2\x80\xa6", A_NORMAL,
			                      PAIR_POPUP);
		break;
	case TUI_LOGIN_METHOD:
	{
		const gchar *methods[4];
		guint n;
		guint i;

		lattice_tui_draw_text(row++, x + 2, w - 4, lattice_homeserver_get_base_url(self->login_hs), A_NORMAL,
		                      PAIR_POPUP_DIM);
		row++;
		lattice_tui_draw_text(row++, x + 2, w - 4, "Sign in with:", A_BOLD, PAIR_POPUP);
		n = login_methods(self, methods);
		for (i = 0; i < n; i++)
		{
			gboolean sel = ((gint)i == self->login_focus);
			g_autofree gchar *line = g_strdup_printf("%s %s", sel ? "\xe2\x9d\xaf" : " ", method_label(methods[i]));

			lattice_tui_fill(row, x + 2, 1, w - 4, sel ? PAIR_POPUP_SEL : PAIR_POPUP);
			lattice_tui_draw_text(row++, x + 3, w - 6, line, sel ? A_BOLD : A_NORMAL,
			                      sel ? PAIR_POPUP_SEL : PAIR_POPUP);
		}
		break;
	}
	case TUI_LOGIN_PASSWORD:
		lattice_tui_draw_text(row++, x + 2, w - 4, lattice_homeserver_get_base_url(self->login_hs), A_NORMAL,
		                      PAIR_POPUP_DIM);
		row++;
		draw_field(row++, x + 2, w - 4, "User", self->login_user->str, FALSE, self->login_focus == 0);
		row++;
		draw_field(row++, x + 2, w - 4, "Password", self->login_pass->str, TRUE, self->login_focus == 1);
		break;
	case TUI_LOGIN_BUSY:
		lattice_tui_draw_text(row, x + 2, w - 4, "Signing in\xe2\x80\xa6", A_NORMAL, PAIR_POPUP);
		break;
	case TUI_LOGIN_BROWSER:
		lattice_tui_draw_text(row++, x + 2, w - 4, "Open this address in a browser:", A_BOLD, PAIR_POPUP);
		row++;
		if (self->login_uri != NULL)
			row += draw_wrapped(row, x + 2, w - 4, MAX(1, y + h - row - 4), self->login_uri, A_NORMAL,
			                    PAIR_LINK);
		row++;
		lattice_tui_draw_text(row, x + 2, w - 4, "Waiting for the browser\xe2\x80\xa6 (Esc cancels)", A_NORMAL,
		                      PAIR_POPUP_DIM);
		break;
	}
	if (self->login_error != NULL)
		draw_wrapped(y + h - 4, x + 2, w - 4, 2, self->login_error, A_BOLD, PAIR_ERROR);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      self->login_step == TUI_LOGIN_PASSWORD
	                      ? "Tab next field \xc2\xb7 Enter sign in \xc2\xb7 Esc back \xc2\xb7 ^C quit"
	                      : self->login_step == TUI_LOGIN_METHOD
	                      ? "j/k or arrows choose \xc2\xb7 Enter continue \xc2\xb7 Esc back \xc2\xb7 ^C quit"
	                      : "Enter continue \xc2\xb7 Esc back \xc2\xb7 ^C quit",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

/* Esc on the login screen: one step back, or away when something is signed in. */
static void
login_back(
	LatticeTuiBackend *self
){
	switch (self->login_step)
	{
	case TUI_LOGIN_PROBING:
	case TUI_LOGIN_BUSY:
	case TUI_LOGIN_BROWSER:
		if (self->login_cancel != NULL)
			g_cancellable_cancel(self->login_cancel);
		break;
	case TUI_LOGIN_PASSWORD:
	case TUI_LOGIN_METHOD:
		self->login_step = (self->login_step == TUI_LOGIN_PASSWORD && login_back_step(self) == TUI_LOGIN_METHOD)
		                   ? TUI_LOGIN_METHOD : TUI_LOGIN_SERVER;
		lattice_tui_wipe_string(self->login_pass);
		break;
	case TUI_LOGIN_SERVER:
	default:
		if (lattice_app_get_active_account(self->app) != NULL)
			self->overlay = TUI_OVERLAY_NONE;
		else
			lattice_tui_set_status(self, "not signed in \xe2\x80\x94 Ctrl+C quits");
		break;
	}
}

static void
login_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	gboolean enter;

	enter = is_enter(ch, function_key);
	if (!function_key && ch == 27)
	{
		login_back(self);
		return;
	}
	self->login_touched = TRUE;
	switch (self->login_step)
	{
	case TUI_LOGIN_SERVER:
		if (enter)
		{
			if (self->login_server->len > 0)
				login_probe(self);
		}
		else
			lattice_tui_field_key(self->login_server, ch, function_key, FIELD_MAX);
		break;
	case TUI_LOGIN_METHOD:
	{
		const gchar *methods[4];
		guint n = login_methods(self, methods);

		if ((function_key && ch == KEY_DOWN) || (!function_key && (ch == 'j' || ch == '\t')))
			self->login_focus = (self->login_focus + 1) % (gint)MAX(n, 1);
		else if ((function_key && (ch == KEY_UP || ch == KEY_BTAB)) || (!function_key && ch == 'k'))
			self->login_focus = (self->login_focus + (gint)n - 1) % (gint)MAX(n, 1);
		else if (enter && n > 0)
		{
			const gchar *method = methods[CLAMP(self->login_focus, 0, (gint)n - 1)];

			if (g_strcmp0(method, "password") == 0)
			{
				self->login_step = TUI_LOGIN_PASSWORD;
				self->login_focus = 0;
			}
			else if (g_strcmp0(method, "qr") == 0)
				lattice_tui_qr_sign_in_open(self, lattice_homeserver_get_base_url(self->login_hs));
			else
				login_start(self, method);
		}
		break;
	}
	case TUI_LOGIN_PASSWORD:
		if ((!function_key && ch == '\t') || (function_key && (ch == KEY_DOWN || ch == KEY_UP || ch == KEY_BTAB)))
			self->login_focus = 1 - self->login_focus;
		else if (enter)
		{
			if (self->login_focus == 0)
				self->login_focus = 1;
			else if (self->login_user->len == 0 || self->login_pass->len == 0)
				login_set_error(self, "enter a user and a password");
			else
				login_start(self, "password");
		}
		else
			lattice_tui_field_key(self->login_focus == 0 ? self->login_user : self->login_pass, ch, function_key,
			                      FIELD_MAX);
		break;
	case TUI_LOGIN_PROBING:
	case TUI_LOGIN_BUSY:
	case TUI_LOGIN_BROWSER:
	default:
		break;
	}
}

/* ── the passphrase prompt ───────────────────────────────────────────── */

static void
draw_passphrase(
	LatticeTuiBackend *self
){
	gint y;
	gint x;
	gint h;
	gint w;
	gint row;
	const gchar *why;

	/* what the answer is for: a store's passphrase, the recovery key, the
	 * account's password */
	why = self->pass_description != NULL && *self->pass_description != '\0' ? self->pass_description
	      : self->pass_create ? "Your sign-in tokens and keys are encrypted with it. It cannot be recovered."
	                          : "Your tokens and keys are encrypted with it.";
	w = 80;
	h = (self->pass_create ? 12 : 10) + lattice_tui_count_rows(why, MIN(w, self->cols - 2) - 4);
	lattice_tui_draw_box(self, &y, &x, &h, &w, self->pass_title != NULL ? self->pass_title : "Unlock lattice");
	row = lattice_tui_draw_rows(y + 3, x + 2, w - 4, 4, why, A_NORMAL, PAIR_POPUP_DIM) + 1;
	draw_field(row++, x + 2, w - 4, "Passphrase", self->pass1->str, TRUE, self->pass_focus == 0);
	if (self->pass_create)
	{
		row++;
		draw_field(row++, x + 2, w - 4, "Again", self->pass2->str, TRUE, self->pass_focus == 1);
	}
	if (self->pass_error != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->pass_error, A_BOLD, PAIR_ERROR);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4, "Enter confirm \xc2\xb7 Esc cancel", A_NORMAL, PAIR_POPUP_DIM);
}

static void
passphrase_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	if (!function_key && ch == 27)
	{
		pass_finish(self, NULL);
		return;
	}
	if (self->pass_create && ((!function_key && ch == '\t') || (function_key && (ch == KEY_DOWN || ch == KEY_UP))))
	{
		self->pass_focus = 1 - self->pass_focus;
		return;
	}
	if (is_enter(ch, function_key))
	{
		g_clear_pointer(&self->pass_error, g_free);
		if (self->pass1->len == 0)
		{
			self->pass_error = g_strdup("enter a passphrase");
			return;
		}
		if (self->pass_create && self->pass_focus == 0)
		{
			self->pass_focus = 1;
			return;
		}
		if (self->pass_create && (self->pass1->len != self->pass2->len ||
		                          memcmp(self->pass1->str, self->pass2->str, self->pass1->len) != 0))
		{
			self->pass_error = g_strdup("the passphrases differ");
			lattice_tui_wipe_string(self->pass2);
			return;
		}
		pass_finish(self, g_strndup(self->pass1->str, self->pass1->len));
		return;
	}
	lattice_tui_field_key(self->pass_focus == 0 ? self->pass1 : self->pass2, ch, function_key, FIELD_MAX);
}

/* ── the account switcher ────────────────────────────────────────────── */

static void
on_signed_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeTuiBackend *self;
	g_autoptr(GError) error = NULL;

	self = LATTICE_TUI_BACKEND(user_data);
	if (!lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, &error))
		lattice_tui_set_status(self, error->message);
	else
		lattice_tui_set_status(self, "signed out");
	if (self->app != NULL && lattice_app_get_active_account(self->app) == NULL && self->overlay == TUI_OVERLAY_NONE)
		lattice_tui_login_open(self);
	g_object_unref(self);
}

static void
draw_accounts(
	LatticeTuiBackend *self
){
	GListModel *accounts;
	LatticeAccount *active;
	gint y;
	gint x;
	gint h;
	gint w;
	guint n;
	guint i;

	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	active = lattice_app_get_active_account(self->app);
	n = g_list_model_get_n_items(accounts);
	w = 80;
	h = (gint)n * 2 + 8;
	lattice_tui_draw_box(self, &y, &x, &h, &w, "Accounts");
	if (n == 0)
		lattice_tui_draw_text(y + 3, x + 2, w - 4, lattice_app_get_demo(self->app)
		                      ? "The offline demo has no accounts." : "No accounts yet: press a to add one.",
		                      A_NORMAL, PAIR_POPUP_DIM);
	self->ov_sel = CLAMP(self->ov_sel, 0, MAX(0, (gint)n - 1));
	for (i = 0; i < n && y + 3 + (gint)i * 2 + 1 < y + h - 3; i++)
	{
		g_autoptr(LatticeAccount) account = g_list_model_get_item(accounts, i);
		g_autofree gchar *label = lattice_account_get_label(account);
		g_autofree gchar *line = NULL;
		g_autofree gchar *state = NULL;
		gboolean sel = ((gint)i == self->ov_sel);
		gint row = y + 3 + (gint)i * 2;
		gshort pair = sel ? PAIR_POPUP_SEL : PAIR_POPUP;

		line = g_strdup_printf("%s %s", account == active ? "\xe2\x97\x8f" : " ", label);
		state = g_strdup_printf("  %s%s%s", lattice_account_get_sync_status(account) != NULL
		                                    ? lattice_account_get_sync_status(account)
		                                    : lattice_sync_state_get_label(lattice_account_get_sync_state(account)),
		                        lattice_account_get_error(account) != NULL ? " \xe2\x80\x94 " : "",
		                        lattice_account_get_error(account) != NULL ? lattice_account_get_error(account) : "");
		lattice_tui_fill(row, x + 1, 2, w - 2, pair);
		lattice_tui_draw_text(row, x + 2, w - 4, line, sel ? A_BOLD : A_NORMAL, pair);
		lattice_tui_draw_text(row + 1, x + 4, w - 6, state, A_NORMAL, sel ? PAIR_POPUP_SEL : PAIR_POPUP_DIM);
	}
	if (self->ov_confirm != NULL)
		lattice_tui_draw_text(y + h - 3, x + 2, w - 4, self->ov_confirm, A_BOLD, PAIR_WARNING);
	lattice_tui_draw_text(y + h - 2, x + 2, w - 4,
	                      "Enter switch \xc2\xb7 a add \xc2\xb7 d sign out \xc2\xb7 j/k move \xc2\xb7 Esc close",
	                      A_NORMAL, PAIR_POPUP_DIM);
}

static void
accounts_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key
){
	GListModel *accounts;
	guint n;
	g_autoptr(LatticeAccount) chosen = NULL;

	accounts = lattice_account_manager_get_accounts(lattice_app_get_accounts(self->app));
	n = g_list_model_get_n_items(accounts);
	if (n > 0)
		chosen = g_list_model_get_item(accounts, (guint)CLAMP(self->ov_sel, 0, (gint)n - 1));

	/* a pending "sign out?" takes y or anything else */
	if (self->ov_confirm != NULL)
	{
		if (!function_key && (ch == 'y' || ch == 'Y') && self->ov_pending_account != NULL)
			lattice_account_logout_async(self->ov_pending_account, FALSE, NULL, on_signed_out, g_object_ref(self));
		g_clear_pointer(&self->ov_confirm, g_free);
		g_clear_object(&self->ov_pending_account);
		return;
	}
	if (!function_key && ch == 27)
	{
		self->overlay = TUI_OVERLAY_NONE;
		return;
	}
	if ((function_key && ch == KEY_DOWN) || (!function_key && ch == 'j'))
		self->ov_sel = MIN(self->ov_sel + 1, MAX(0, (gint)n - 1));
	else if ((function_key && ch == KEY_UP) || (!function_key && ch == 'k'))
		self->ov_sel = MAX(self->ov_sel - 1, 0);
	else if (!function_key && ch == 'a')
		lattice_tui_login_open(self);
	else if (!function_key && ch == 'd' && chosen != NULL)
	{
		g_autofree gchar *label = lattice_account_get_label(chosen);

		self->ov_confirm = g_strdup_printf("Sign out of %s? y/n", label);
		g_set_object(&self->ov_pending_account, chosen);
	}
	else if (is_enter(ch, function_key) && chosen != NULL)
	{
		g_autoptr(GError) error = NULL;

		if (!lattice_account_manager_set_active(lattice_app_get_accounts(self->app),
		                                        lattice_account_get_user_id(chosen), &error))
			lattice_tui_set_status(self, error->message);
		self->overlay = TUI_OVERLAY_NONE;
	}
}

/* ── dispatch ────────────────────────────────────────────────────────── */

/* Draws the login screen, the passphrase prompt or the account switcher. */
void
lattice_tui_account_overlay_draw(
	LatticeTuiBackend *self
){
	switch (self->overlay)
	{
	case TUI_OVERLAY_LOGIN:
		draw_login(self);
		break;
	case TUI_OVERLAY_PASSPHRASE:
		draw_passphrase(self);
		break;
	case TUI_OVERLAY_ACCOUNTS:
		draw_accounts(self);
		break;
	default:
		break;
	}
}

/* Keys for those three overlays.  Returns FALSE when not one of them. */
gboolean
lattice_tui_account_overlay_key(
	LatticeTuiBackend *self,
	wint_t             ch,
	gboolean           function_key,
	gboolean           alt
){
	(void)alt;
	switch (self->overlay)
	{
	case TUI_OVERLAY_LOGIN:
		login_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_PASSPHRASE:
		passphrase_key(self, ch, function_key);
		return TRUE;
	case TUI_OVERLAY_ACCOUNTS:
		accounts_key(self, ch, function_key);
		return TRUE;
	default:
		return FALSE;
	}
}
