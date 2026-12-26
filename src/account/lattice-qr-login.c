/* lattice-qr-login.c - sign in with QR (MSC4108): link a new device, or sign this one in
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeQrLogin drives matrix-glib's MatrixQrLogin (MSC4108 over the
 * MSC4388 rendezvous, docs/e2ee/qr-login.org in deps/matrix-glib) for one
 * attempt, on either side:
 *
 *   link (existing device)  lattice_qr_login_new_link(): this signed-in
 *                           account, which holds the cross-signing keys,
 *                           approves a new device and shares the
 *                           cross-signing and backup secrets with it
 *   sign in (new device)    lattice_qr_login_new_sign_in(): a new account
 *                           obtains an OAuth 2.0 login through the device
 *                           authorization grant, signs in like any other
 *                           sign-in (lattice_account_login_session_internal())
 *                           and imports the secrets
 *
 * Either side may show the code (lattice_qr_login_start_async() without a
 * scanned payload) or scan the other's (with the bytes lattice's zbar path
 * decoded).  The side that showed the code asks the user for the two
 * digits the other side shows (CONFIRM_CODE) and runs nothing before they
 * match; a wrong code ends the attempt for good.  The existing device
 * opens the consent page through LatticeAccount::open-uri.
 *
 * Secrets.  The QR payload and its module bitmap carry the generator's
 * one-time key and the rendezvous id: they are kept in wipe-on-free
 * memory (matrix_secure_bytes_*), never logged and never written to a
 * file; lattice_qr_login_render_text() lines are wiped by
 * lattice_qr_login_free_text().  The encryption secrets travel inside
 * matrix-glib only.  Every transport gets matrix.proxy: a new device that
 * scans builds its own MatrixHttp for the homeserver the code names (with
 * the proxy), so matrix-glib never connects around it.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "bridge/lattice-event-convert-private.h"
#include "ipc/lattice-remote-private.h"
#include "security/lattice-security-private.h"

#include <string.h>

/**
 * LatticeQrLogin:
 *
 * One sign-in-with-QR attempt (either side).
 */
struct _LatticeQrLogin
{
	GObject                parent_instance;

	gboolean               new_device;
	gboolean               demo;
	LatticeAccount        *account;      /* link: the existing account; sign in: the new one */
	LatticeAccountManager *manager;      /* sign in: where the new account goes */
	gchar                 *base_url;     /* sign in: the homeserver, or NULL until scanned */
	MatrixQrLogin         *login;
	MatrixLoginOidc       *oidc;
	LatticeQrLoginState    state;
	gchar                 *status;
	GBytes                *payload;      /* the QR payload shown (wiped) */
	GBytes                *modules;      /* its module bitmap (wiped) */
	guint                  width;
	guint                  check_code;
	gchar                 *user_code;
	gchar                 *verification_uri;
	GTask                 *task;         /* the running attempt */
	gulong                 crypto_id;

	/* a client of the lattice daemon, which does all of it */
	gchar                 *id;           /* what both sides call the attempt, or NULL */
	LatticeDaemonClient   *daemon;       /* ref, with @id */
	gulong                 event_id;
	GCancellable *sign_in_cancel;   /* the new account's sign-in, cancelled with the attempt */
};

G_DEFINE_FINAL_TYPE(LatticeQrLogin, lattice_qr_login, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_STATE,
	PROP_STATUS_TEXT,
	PROP_CHECK_CODE,
	PROP_USER_CODE,
	PROP_VERIFICATION_URI,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static const GEnumValue state_values[] = {
	{ LATTICE_QR_LOGIN_STATE_IDLE, "LATTICE_QR_LOGIN_STATE_IDLE", "idle" },
	{ LATTICE_QR_LOGIN_STATE_STARTING, "LATTICE_QR_LOGIN_STATE_STARTING", "starting" },
	{ LATTICE_QR_LOGIN_STATE_SHOWING, "LATTICE_QR_LOGIN_STATE_SHOWING", "showing" },
	{ LATTICE_QR_LOGIN_STATE_CONNECTING, "LATTICE_QR_LOGIN_STATE_CONNECTING", "connecting" },
	{ LATTICE_QR_LOGIN_STATE_CONFIRM_CODE, "LATTICE_QR_LOGIN_STATE_CONFIRM_CODE", "confirm-code" },
	{ LATTICE_QR_LOGIN_STATE_SHOW_CODE, "LATTICE_QR_LOGIN_STATE_SHOW_CODE", "show-code" },
	{ LATTICE_QR_LOGIN_STATE_WAITING, "LATTICE_QR_LOGIN_STATE_WAITING", "waiting" },
	{ LATTICE_QR_LOGIN_STATE_SIGNING_IN, "LATTICE_QR_LOGIN_STATE_SIGNING_IN", "signing-in" },
	{ LATTICE_QR_LOGIN_STATE_DONE, "LATTICE_QR_LOGIN_STATE_DONE", "done" },
	{ LATTICE_QR_LOGIN_STATE_FAILED, "LATTICE_QR_LOGIN_STATE_FAILED", "failed" },
	{ 0, NULL, NULL }
};

/**
 * lattice_qr_login_state_get_type:
 *
 * Returns: the #GType of #LatticeQrLoginState
 */
GType
lattice_qr_login_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeQrLoginState"), state_values));
	return (GType)id;
}

/* ── state ───────────────────────────────────────────────────────────── */

static void
set_status(
	LatticeQrLogin *self,
	const gchar    *text
){
	if (g_strcmp0(self->status, text) == 0)
		return;
	g_free(self->status);
	self->status = g_strdup(text);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATUS_TEXT]);
}

/* The attempt ended already; what still comes in changes nothing. */
static gboolean
is_over(
	LatticeQrLogin *self
){
	return self->state == LATTICE_QR_LOGIN_STATE_DONE || self->state == LATTICE_QR_LOGIN_STATE_FAILED;
}

static void
set_state(
	LatticeQrLogin      *self,
	LatticeQrLoginState  state,
	const gchar         *status
){
	gboolean changed = self->state != state;

	if (is_over(self))
		return;
	/* both at once: whoever is told may cancel, which is then the last word */
	self->state = state;
	g_object_freeze_notify(G_OBJECT(self));
	set_status(self, status);
	if (changed)
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
	g_object_thaw_notify(G_OBJECT(self));
}

/*
 * describe:
 *
 * A sentence for an error from matrix-glib: the error codes it documents
 * for sign in with QR, else its (sanitised, bounded) message.  Never a
 * secret: matrix-glib keeps them out of its errors.
 */
static gchar *
describe(
	const GError *error
){
	if (error == NULL)
		return g_strdup("Sign in with QR failed");
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return g_strdup("Cancelled");
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
		return g_strdup("The new device was not approved");
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
		return g_strdup("The code expired: start again");
	if (error->domain == MATRIX_ERROR && error->code == MATRIX_ERROR_UNTRUSTED)
		return g_strdup("The codes did not match: start again, and compare the two digits carefully");
	if (error->domain == MATRIX_ERROR && error->code == MATRIX_ERROR_NOT_SUPPORTED)
		return g_strdup("This homeserver does not support signing in with a QR code");
	if (error->domain == MATRIX_ERROR && error->code == MATRIX_ERROR_CRYPTO)
		return g_strdup("The connection between the devices was tampered with; nothing was shared");
	return lattice_convert_clean_line(error->message, 160);
}

/* Ends the attempt with @error (taken). */
static void
fail(
	LatticeQrLogin *self,
	GError         *error
){
	GTask *task;
	g_autofree gchar *line = describe(error);

	if (is_over(self))
	{
		g_error_free(error);
		return;
	}
	set_state(self, LATTICE_QR_LOGIN_STATE_FAILED, line);
	task = g_steal_pointer(&self->task);
	if (task == NULL)
	{
		g_error_free(error);
		return;
	}
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
succeed(
	LatticeQrLogin *self,
	const gchar    *status
){
	GTask *task;

	if (is_over(self))
		return;
	set_state(self, LATTICE_QR_LOGIN_STATE_DONE, status);
	task = g_steal_pointer(&self->task);
	if (task == NULL)
		return;
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
release_crypto_watch(
	LatticeQrLogin *self
){
	if (self->crypto_id != 0 && self->account != NULL)
		g_clear_signal_handler(&self->crypto_id, lattice_account_get_security(self->account));
	self->crypto_id = 0;
}

static void
lattice_qr_login_dispose(
	GObject *object
){
	LatticeQrLogin *self;

	self = LATTICE_QR_LOGIN(object);
	if (self->daemon != NULL)
	{
		g_clear_signal_handler(&self->event_id, self->daemon);
		g_clear_object(&self->daemon);
	}
	g_clear_pointer(&self->id, g_free);
	release_crypto_watch(self);
	if (self->login != NULL)
	{
		g_signal_handlers_disconnect_by_data(self->login, self);
		if (self->state != LATTICE_QR_LOGIN_STATE_DONE && self->state != LATTICE_QR_LOGIN_STATE_FAILED &&
		    self->state != LATTICE_QR_LOGIN_STATE_IDLE)
			matrix_qr_login_cancel(self->login);
		g_clear_object(&self->login);
	}
	g_clear_object(&self->oidc);
	g_clear_object(&self->sign_in_cancel);
	g_clear_object(&self->account);
	g_clear_object(&self->manager);
	G_OBJECT_CLASS(lattice_qr_login_parent_class)->dispose(object);
}

static void
lattice_qr_login_finalize(
	GObject *object
){
	LatticeQrLogin *self;

	self = LATTICE_QR_LOGIN(object);
	/* both are matrix_secure_bytes: wiped when the last reference goes */
	g_clear_pointer(&self->payload, g_bytes_unref);
	g_clear_pointer(&self->modules, g_bytes_unref);
	g_free(self->status);
	g_free(self->base_url);
	g_free(self->user_code);
	g_free(self->verification_uri);
	G_OBJECT_CLASS(lattice_qr_login_parent_class)->finalize(object);
}

static void
lattice_qr_login_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeQrLogin *self;

	self = LATTICE_QR_LOGIN(object);
	switch (prop_id)
	{
	case PROP_STATE:
		g_value_set_enum(value, self->state);
		break;
	case PROP_STATUS_TEXT:
		g_value_set_string(value, self->status);
		break;
	case PROP_CHECK_CODE:
		g_value_set_uint(value, self->check_code);
		break;
	case PROP_USER_CODE:
		g_value_set_string(value, self->user_code);
		break;
	case PROP_VERIFICATION_URI:
		g_value_set_string(value, self->verification_uri);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_qr_login_class_init(
	LatticeQrLoginClass *klass
){
	GObjectClass *object_class;
	GParamFlags ro;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_qr_login_dispose;
	object_class->finalize = lattice_qr_login_finalize;
	object_class->get_property = lattice_qr_login_get_property;
	ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;

	/**
	 * LatticeQrLogin:state:
	 *
	 * Where the attempt stands; frontends redraw on its notify.
	 */
	props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, LATTICE_TYPE_QR_LOGIN_STATE,
	                                      LATTICE_QR_LOGIN_STATE_IDLE, ro);
	/**
	 * LatticeQrLogin:status-text:
	 *
	 * One plain-text line on what happens or what went wrong.
	 */
	props[PROP_STATUS_TEXT] = g_param_spec_string("status-text", NULL, NULL, NULL, ro);
	/**
	 * LatticeQrLogin:check-code:
	 *
	 * The two-digit code (10-99) both devices derive once connected; 0
	 * before.
	 */
	props[PROP_CHECK_CODE] = g_param_spec_uint("check-code", NULL, NULL, 0, 99, 0, ro);
	/**
	 * LatticeQrLogin:user-code:
	 *
	 * New device: the code the consent page shows, to compare.
	 */
	props[PROP_USER_CODE] = g_param_spec_string("user-code", NULL, NULL, NULL, ro);
	/**
	 * LatticeQrLogin:verification-uri:
	 *
	 * Existing device: the consent page opened for the user (also sent
	 * through #LatticeAccount::open-uri).
	 */
	props[PROP_VERIFICATION_URI] = g_param_spec_string("verification-uri", NULL, NULL, NULL, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_qr_login_init(
	LatticeQrLogin *self
){
	self->state = LATTICE_QR_LOGIN_STATE_IDLE;
	self->sign_in_cancel = g_cancellable_new();
}

/* ── construction ────────────────────────────────────────────────────── */

static LatticeConfig *
manager_config(
	LatticeAccountManager *manager
){
	return (manager != NULL) ? lattice_account_manager_get_config(manager) : NULL;
}

/* ── a client of the daemon ──────────────────────────────────────────── */

static void
on_told(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(JsonObject) reply = NULL;
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)user_data;
	reply = lattice_daemon_client_finish_internal(result, &error);
	if (reply == NULL)
		g_debug("sign in with QR: %s", error->message);
}

/* @method about this attempt; takes @params. */
static void
remote_tell(
	LatticeQrLogin *self,
	const gchar    *method,
	JsonObject     *params
){
	lattice_ipc_set_string(params, "id", self->id);
	lattice_daemon_client_request_internal(self->daemon, NULL, method, params, NULL, on_told, NULL);
}

/* How the attempt goes, as the daemon says (qr.state). */
static void
on_remote_state(
	LatticeDaemonClient *daemon,
	JsonObject          *params,
	gpointer             user_data
){
	LatticeQrLogin *self = user_data;
	const gchar *uri = lattice_ipc_get_string(params, "uri");
	const gchar *modules = lattice_ipc_get_string(params, "modules");
	guint code = (guint)CLAMP(lattice_ipc_get_int(params, "check_code", 0), 0, 9999);

	(void)daemon;
	if (g_strcmp0(lattice_ipc_get_string(params, "id"), self->id) != 0 || self->task == NULL)
		return;
	g_clear_pointer(&self->modules, g_bytes_unref);
	if (modules != NULL)
	{
		gsize length = 0;
		guchar *data = g_base64_decode(modules, &length);

		self->width = (guint)CLAMP(lattice_ipc_get_int(params, "width", 0), 0, 512);
		if (length >= (gsize)self->width * self->width)
			self->modules = matrix_secure_bytes_new(data, length);
		matrix_secure_wipe(data, length);
		g_free(data);
	}
	if (code != self->check_code)
	{
		self->check_code = code;
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CHECK_CODE]);
	}
	if (g_strcmp0(self->user_code, lattice_ipc_get_string(params, "user_code")) != 0)
	{
		g_free(self->user_code);
		self->user_code = g_strdup(lattice_ipc_get_string(params, "user_code"));
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_USER_CODE]);
	}
	if (uri != NULL && g_strcmp0(self->verification_uri, uri) != 0)
	{
		g_free(self->verification_uri);
		self->verification_uri = g_strdup(uri);
		g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VERIFICATION_URI]);
		if (self->account != NULL && !self->new_device)
			g_signal_emit_by_name(self->account, "open-uri", uri);
	}
	/* how it ended comes with the answer (on_remote_finished()) */
	{
		LatticeQrLoginState state = (LatticeQrLoginState)lattice_ipc_get_enum(params, "state", LATTICE_TYPE_QR_LOGIN_STATE,
		                                                                      LATTICE_QR_LOGIN_STATE_FAILED);

		if (state != LATTICE_QR_LOGIN_STATE_DONE && state != LATTICE_QR_LOGIN_STATE_FAILED)
			set_state(self, state, lattice_ipc_get_string(params, "status"));
		else
		{
			g_free(self->status);
			self->status = g_strdup(lattice_ipc_get_string(params, "status"));
		}
	}
}

static void
on_remote_finished(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(LatticeQrLogin) self = user_data;
	g_autoptr(JsonObject) reply = NULL;
	g_autofree gchar *status = g_strdup(self->status);
	GError *error = NULL;

	(void)source;
	reply = lattice_daemon_client_finish_internal(result, &error);
	/* cancelled here meanwhile */
	if (self->task == NULL)
	{
		g_clear_error(&error);
		return;
	}
	if (reply == NULL)
	{
		fail(self, error);
		return;
	}
	/* the new account is one of the daemon's, and so of this client */
	if (self->new_device && lattice_ipc_get_string(reply, "user_id") != NULL)
		g_set_object(&self->account, lattice_account_manager_lookup(self->manager,
		                                                           lattice_ipc_get_string(reply, "user_id")));
	succeed(self, status != NULL ? status : "Signed in");
}

static void
remote_start(
	LatticeQrLogin *self,
	GBytes         *scanned
){
	JsonObject *params = json_object_new();

	lattice_ipc_set_string(params, "id", self->id);
	json_object_set_boolean_member(params, "new_device", self->new_device);
	lattice_ipc_set_string(params, "homeserver", self->base_url);
	if (scanned != NULL)
	{
		gsize length;
		const guchar *data = g_bytes_get_data(scanned, &length);
		gchar *text = g_base64_encode(data != NULL ? data : (const guchar *)"", length);

		lattice_ipc_set_string(params, "scanned", text);
		matrix_secure_free_string(text);
	}
	set_state(self, scanned != NULL ? LATTICE_QR_LOGIN_STATE_CONNECTING : LATTICE_QR_LOGIN_STATE_STARTING,
	          scanned != NULL ? "Connecting to the other device" : "Preparing a code");
	lattice_daemon_client_request_internal(self->daemon, self->new_device ? NULL : self->account, "qr.start", params, NULL,
	                                       on_remote_finished, g_object_ref(self));
}

static void
go_remote(
	LatticeQrLogin        *self,
	LatticeAccountManager *manager
){
	self->id = g_uuid_string_random();
	self->daemon = g_object_ref(lattice_account_manager_get_daemon_client_internal(manager));
	self->event_id = g_signal_connect(self->daemon, "qr-state", G_CALLBACK(on_remote_state), self);
}

/**
 * lattice_qr_login_new_link:
 * @account: a signed-in account
 * @error: return location for a #GError
 *
 * "Link a new device": this account approves a new device and shares its
 * cross-signing and key backup secrets with it.  Refused while
 * encryption does not run or this session lacks the cross-signing keys
 * (the new device could not be verified).
 *
 * Returns: (transfer full) (nullable): the attempt, or %NULL
 */
LatticeQrLogin *
lattice_qr_login_new_link(
	LatticeAccount  *account,
	GError         **error
){
	LatticeQrLogin *self;
	MatrixCryptoMachine *machine;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(account), NULL);
	if (lattice_account_get_remote_internal(account) != NULL)
	{
		LatticeSecurityCenter *security = lattice_account_get_security(account);

		if (lattice_security_center_get_crypto_state(security) != LATTICE_CRYPTO_STATE_READY ||
		    !lattice_security_center_get_has_cross_signing_keys(security))
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
			                    lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_READY
			                    ? "verify this session or set up recovery first, so the new device can be verified"
			                    : "end-to-end encryption is not running for this account");
			return NULL;
		}
		self = g_object_new(LATTICE_TYPE_QR_LOGIN, NULL);
		self->account = g_object_ref(account);
		go_remote(self, lattice_account_get_manager_internal(account));
		return self;
	}
	machine = lattice_account_get_crypto_internal(account);
	if (lattice_account_get_client_internal(account) == NULL || machine == NULL ||
	    !matrix_crypto_machine_is_ready(machine))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "end-to-end encryption is not running for this account");
		return NULL;
	}
	if (!matrix_crypto_machine_has_cross_signing_keys(machine))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED,
		                    "verify this session or set up recovery first, so the new device can be verified");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_QR_LOGIN, NULL);
	self->account = g_object_ref(account);
	return self;
}

/**
 * lattice_qr_login_new_sign_in:
 * @manager: the account manager the new account joins
 * @base_url: (nullable): the homeserver (lattice_homeserver_get_base_url()),
 *   needed to show a code; %NULL when this device only scans (the code
 *   names the homeserver)
 * @error: return location for a #GError
 *
 * "Sign in with QR" on the sign-in page: this device becomes a new
 * session of an account signed in elsewhere.  Offer it only when
 * lattice_homeserver_supports_qr_login() is %TRUE.
 *
 * Returns: (transfer full) (nullable): the attempt, or %NULL
 */
LatticeQrLogin *
lattice_qr_login_new_sign_in(
	LatticeAccountManager  *manager,
	const gchar            *base_url,
	GError                **error
){
	LatticeQrLogin *self;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT_MANAGER(manager), NULL);
	if (lattice_account_manager_get_daemon_client_internal(manager) != NULL)
	{
		self = g_object_new(LATTICE_TYPE_QR_LOGIN, NULL);
		self->new_device = TRUE;
		self->manager = g_object_ref(manager);
		self->base_url = g_strdup(base_url);
		go_remote(self, manager);
		return self;
	}
	if (lattice_account_manager_open_secret_store_internal(manager) == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_DENIED, "the secret store is locked; unlock it first");
		return NULL;
	}
	self = g_object_new(LATTICE_TYPE_QR_LOGIN, NULL);
	self->new_device = TRUE;
	self->manager = g_object_ref(manager);
	self->base_url = g_strdup(base_url);
	return self;
}

/**
 * lattice_qr_login_new_demo:
 * @new_device: which side to pretend to be
 *
 * An offline attempt for the demo and screenshots: it shows a stand-in
 * code (no secret in it), check code 42, and contacts nothing.
 *
 * Returns: (transfer full): the attempt
 */
LatticeQrLogin *
lattice_qr_login_new_demo(
	gboolean new_device
){
	LatticeQrLogin *self;
	g_autoptr(GBytes) payload = NULL;

	self = g_object_new(LATTICE_TYPE_QR_LOGIN, NULL);
	self->demo = TRUE;
	self->new_device = new_device;
	payload = g_bytes_new_static("MATRIX demo sign-in code", 24);
	self->modules = lattice_qr_encode(payload, &self->width, NULL);
	self->state = LATTICE_QR_LOGIN_STATE_SHOWING;
	self->status = g_strdup(new_device ? "Scan this code with a device that is already signed in"
	                                   : "Scan this code with the new device");
	return self;
}

/* ── matrix-glib's signals ───────────────────────────────────────────── */

/* Existing device: the new device wants the user's consent. */
static gboolean
on_verification_uri(
	MatrixQrLogin *login,
	const gchar   *uri,
	gpointer       user_data
){
	LatticeQrLogin *self;

	self = LATTICE_QR_LOGIN(user_data);
	if (self->account == NULL || uri == NULL || !g_utf8_validate(uri, -1, NULL))
		return FALSE;
	g_free(self->verification_uri);
	self->verification_uri = g_strdup(uri);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VERIFICATION_URI]);
	set_state(self, LATTICE_QR_LOGIN_STATE_WAITING, "Approve the new device in your browser");
	/* the frontend's open-uri handler shows or opens it, as for SSO */
	g_signal_emit_by_name(self->account, "open-uri", uri);
	return TRUE;
}

/* New device: the code the consent page shows. */
static void
on_user_code(
	MatrixQrLogin *login,
	const gchar   *code,
	gpointer       user_data
){
	LatticeQrLogin *self;

	self = LATTICE_QR_LOGIN(user_data);
	g_free(self->user_code);
	self->user_code = lattice_convert_clean_line(code, 32);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_USER_CODE]);
	set_state(self, LATTICE_QR_LOGIN_STATE_WAITING, "Approve this device on your other device");
}

/* ── the run ─────────────────────────────────────────────────────────── */

static gboolean
cancelled(
	LatticeQrLogin *self
){
	if (self->task != NULL && g_task_return_error_if_cancelled(self->task))
	{
		g_clear_object(&self->task);
		set_state(self, LATTICE_QR_LOGIN_STATE_FAILED, "Cancelled");
		return TRUE;
	}
	return FALSE;
}

static void
on_imported(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQrLogin *self;
	g_autoptr(GError) error = NULL;
	guint count;

	self = LATTICE_QR_LOGIN(user_data);
	count = matrix_qr_login_import_secrets_finish(MATRIX_QR_LOGIN(source), result, &error);
	if (error != NULL)
	{
		g_autofree gchar *line = describe(error);

		/* signed in anyway; verification can happen the usual way */
		g_message("sign in with QR: the secrets were not imported: %s", line);
		succeed(self, "Signed in. Verify this session from another one to read older messages");
	}
	else
	{
		(void)count;
		succeed(self, "Signed in and verified");
	}
	g_object_unref(self);
}

/* New device: once the new account's encryption runs, import the secrets. */
static void
import_when_ready(
	LatticeQrLogin *self
){
	LatticeSecurityCenter *security;
	MatrixCryptoMachine *machine;

	security = lattice_account_get_security(self->account);
	if (lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_STARTING)
		return;
	release_crypto_watch(self);
	machine = lattice_account_get_crypto_internal(self->account);
	if (machine == NULL || !matrix_crypto_machine_is_ready(machine))
	{
		succeed(self, "Signed in, but encryption did not start");
		return;
	}
	matrix_qr_login_import_secrets_async(self->login, machine, NULL, on_imported, g_object_ref(self));
}

static void
on_crypto_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	import_when_ready(LATTICE_QR_LOGIN(user_data));
}

static void
on_undone(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	(void)user_data;
	(void)lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, NULL);
}

/* The user cancelled, but the account is in: out again, on the server too.
 * What an earlier sign-in of the user left here stays. */
static void
undo_sign_in(
	LatticeQrLogin *self
){
	release_crypto_watch(self);
	if (self->new_device && self->account != NULL && lattice_account_get_signed_in(self->account))
		lattice_account_logout_async(self->account, FALSE, NULL, on_undone, NULL);
}

static void
on_new_account_signed_in(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQrLogin *self;
	GError *error;

	self = LATTICE_QR_LOGIN(user_data);
	error = NULL;
	if (!lattice_account_login_finish(LATTICE_ACCOUNT(source), result, &error))
	{
		fail(self, error);
		g_object_unref(self);
		return;
	}
	if (is_over(self))
	{
		/* cancelled as it finished */
		undo_sign_in(self);
		g_object_unref(self);
		return;
	}
	set_state(self, LATTICE_QR_LOGIN_STATE_SIGNING_IN, "Importing your encryption keys");
	if (is_over(self))
	{
		g_object_unref(self);
		return;
	}
	self->crypto_id = g_signal_connect(lattice_account_get_security(self->account), "notify::crypto-state",
	                                   G_CALLBACK(on_crypto_state), self);
	import_when_ready(self);
	g_object_unref(self);
}

static void
on_run(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQrLogin *self;
	MatrixSession *session;
	GError *error;

	self = LATTICE_QR_LOGIN(user_data);
	error = NULL;
	if (!matrix_qr_login_run_finish(MATRIX_QR_LOGIN(source), result, &error))
	{
		fail(self, error);
		g_object_unref(self);
		return;
	}
	if (!self->new_device)
	{
		succeed(self, "The new device is signed in and verified");
		g_object_unref(self);
		return;
	}
	session = matrix_qr_login_get_session(self->login);
	if (session == NULL || self->base_url == NULL)
	{
		fail(self, g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_FAILED, "no session came back"));
		g_object_unref(self);
		return;
	}
	/* cancelled meanwhile: the server has made the device all the same, and
	 * a sign-in that is cancelled from the start logs it out */
	if (!is_over(self))
		set_state(self, LATTICE_QR_LOGIN_STATE_SIGNING_IN, "Signing in");
	self->account = lattice_account_manager_new_account(self->manager, self->base_url, &error);
	if (self->account == NULL)
	{
		fail(self, error);
		g_object_unref(self);
		return;
	}
	lattice_account_login_session_internal(self->account, session, self->sign_in_cancel, on_new_account_signed_in, self);
}

static void
run(
	LatticeQrLogin *self
){
	set_state(self, LATTICE_QR_LOGIN_STATE_WAITING, self->new_device
	          ? "Waiting for the other device" : "Waiting for the new device");
	matrix_qr_login_run_async(self->login, NULL, on_run, g_object_ref(self));
}

static void
on_connected(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQrLogin *self;
	GError *error;
	gboolean scanner;

	self = LATTICE_QR_LOGIN(user_data);
	error = NULL;
	if (!matrix_qr_login_connect_finish(MATRIX_QR_LOGIN(source), result, &error))
	{
		fail(self, error);
		g_object_unref(self);
		return;
	}
	if (cancelled(self))
	{
		matrix_qr_login_cancel(self->login);
		g_object_unref(self);
		return;
	}
	self->check_code = matrix_qr_login_get_check_code(self->login);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CHECK_CODE]);
	/* the QR code is spent: drop it */
	scanner = (self->payload == NULL);
	g_clear_pointer(&self->payload, g_bytes_unref);
	g_clear_pointer(&self->modules, g_bytes_unref);
	if (scanner)
	{
		/* the scanner shows the code; the other device confirms it */
		set_state(self, LATTICE_QR_LOGIN_STATE_SHOW_CODE, "Type this code on the other device");
		run(self);
		/* run() moved to WAITING; keep showing the code until there is news */
		set_state(self, LATTICE_QR_LOGIN_STATE_SHOW_CODE, "Type this code on the other device");
	}
	else
		set_state(self, LATTICE_QR_LOGIN_STATE_CONFIRM_CODE, "Enter the two digits the other device shows");
	g_object_unref(self);
}

static void
on_shown(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	LatticeQrLogin *self;
	g_autoptr(GBytes) payload = NULL;
	GError *error;

	self = LATTICE_QR_LOGIN(user_data);
	error = NULL;
	payload = matrix_qr_login_show_finish(MATRIX_QR_LOGIN(source), result, &error);
	if (payload == NULL)
	{
		fail(self, error);
		g_object_unref(self);
		return;
	}
	/* a wipe-on-free copy: the payload names the rendezvous and the key */
	self->payload = matrix_secure_bytes_new(g_bytes_get_data(payload, NULL), g_bytes_get_size(payload));
	self->modules = lattice_qr_encode(self->payload, &self->width, &error);
	if (self->modules == NULL)
	{
		matrix_qr_login_cancel(self->login);
		fail(self, error);
		g_object_unref(self);
		return;
	}
	set_state(self, LATTICE_QR_LOGIN_STATE_SHOWING, self->new_device
	          ? "Scan this code with a device that is already signed in"
	          : "Scan this code with the new device");
	matrix_qr_login_connect_async(self->login, NULL, NULL, on_connected, self);
}

/* New device: an http for @base_url with matrix.proxy, or NULL (error set). */
static MatrixHttp *
new_device_http(
	LatticeQrLogin  *self,
	const gchar     *base_url,
	GError         **error
){
	LatticeConfig *config;
	MatrixHttp *http;

	config = manager_config(self->manager);
	http = matrix_http_new(base_url, config != NULL &&
	                       lattice_config_get_boolean(config, "matrix.allow_insecure_loopback"), error);
	if (http != NULL && !lattice_transport_configure_internal(http, config, error))
		g_clear_object(&http);
	return http;
}

/* Builds the matrix-glib side once the homeserver is known. */
static gboolean
prepare(
	LatticeQrLogin  *self,
	GBytes          *scanned,
	GError         **error
){
	if (!self->new_device)
	{
		self->login = matrix_qr_login_new_for_existing_device(lattice_account_get_client_internal(self->account),
		                                                      lattice_account_get_crypto_internal(self->account));
	}
	else
	{
		g_autoptr(MatrixHttp) http = NULL;
		LatticeConfig *config;

		if (scanned != NULL)
		{
			MatrixQrLoginIntent intent;
			g_autofree gchar *key = NULL;
			g_autofree gchar *rendezvous = NULL;
			g_autofree gchar *base = NULL;

			/* the code names the homeserver: connect there, through the proxy */
			if (!matrix_qr_login_parse_qr(scanned, &intent, &key, &rendezvous, &base, error))
				return FALSE;
			if (intent != MATRIX_QR_LOGIN_INTENT_EXISTING_DEVICE)
			{
				g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID,
				                    "that code is from another new device: scan the one a signed-in device shows");
				return FALSE;
			}
			g_free(self->base_url);
			self->base_url = g_steal_pointer(&base);
		}
		if (self->base_url == NULL)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no homeserver to sign in to");
			return FALSE;
		}
		http = new_device_http(self, self->base_url, error);
		if (http == NULL)
			return FALSE;
		self->oidc = matrix_login_oidc_new("http://127.0.0.1/", "lattice", "https://gitlab.com/zachpodbielniak/lattice");
		self->login = matrix_qr_login_new_for_new_device(self->oidc, http);
		config = manager_config(self->manager);
		matrix_qr_login_set_allow_insecure_loopback(self->login, config != NULL &&
		                                            lattice_config_get_boolean(config,
		                                                                       "matrix.allow_insecure_loopback"));
	}
	g_signal_connect(self->login, "verification-uri", G_CALLBACK(on_verification_uri), self);
	g_signal_connect(self->login, "user-code", G_CALLBACK(on_user_code), self);
	return TRUE;
}

/**
 * lattice_qr_login_start_async: (finish-func finish)
 * @self: a #LatticeQrLogin in state %LATTICE_QR_LOGIN_STATE_IDLE
 * @scanned: (nullable): the other device's code, as decoded by
 *   lattice_qr_decode_image() or lattice_qr_payload_from_scanner(); %NULL
 *   to show a code here (lattice_qr_login_get_qr_modules())
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_qr_login_finish()
 * @user_data: data for @callback
 *
 * Runs the whole attempt; #LatticeQrLogin:state tells the frontend what
 * to show on the way.  Showing a code stops at
 * %LATTICE_QR_LOGIN_STATE_CONFIRM_CODE until
 * lattice_qr_login_confirm_check_code() gets the right digits.  On a new
 * device it completes once the account is signed in (and its encryption
 * secrets imported); lattice_qr_login_get_account() returns it.
 */
void
lattice_qr_login_start_async(
	LatticeQrLogin      *self,
	GBytes              *scanned,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	GError *error;

	g_return_if_fail(LATTICE_IS_QR_LOGIN(self));
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_qr_login_start_async);
	if (self->demo)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the demo account is offline");
		g_object_unref(task);
		return;
	}
	if (self->state != LATTICE_QR_LOGIN_STATE_IDLE || self->task != NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_CONFLICT,
		                        "this attempt already ran; start a new one");
		g_object_unref(task);
		return;
	}
	self->task = task;
	if (self->id != NULL)
	{
		remote_start(self, scanned);
		return;
	}
	error = NULL;
	if (!prepare(self, scanned, &error))
	{
		fail(self, error);
		return;
	}
	if (scanned == NULL)
	{
		set_state(self, LATTICE_QR_LOGIN_STATE_STARTING, "Preparing a code");
		matrix_qr_login_show_async(self->login, NULL, on_shown, g_object_ref(self));
		return;
	}
	set_state(self, LATTICE_QR_LOGIN_STATE_CONNECTING, "Connecting to the other device");
	matrix_qr_login_connect_async(self->login, scanned, NULL, on_connected, g_object_ref(self));
}

/**
 * lattice_qr_login_finish:
 * @self: a #LatticeQrLogin
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the new device is signed in
 */
gboolean
lattice_qr_login_finish(
	LatticeQrLogin  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * lattice_qr_login_confirm_check_code:
 * @self: a #LatticeQrLogin in state %LATTICE_QR_LOGIN_STATE_CONFIRM_CODE
 * @code: the two digits the user typed
 * @error: return location for a #GError
 *
 * The device that showed the code checks the digits the other device
 * shows.  A match lets the attempt go on; a mismatch ends it for good
 * (the rendezvous is closed: start again).
 *
 * Returns: %TRUE when the codes match
 */
gboolean
lattice_qr_login_confirm_check_code(
	LatticeQrLogin  *self,
	guint            code,
	GError         **error
){
	GError *local;

	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), FALSE);
	if (self->id != NULL)
	{
		JsonObject *params;

		if (self->state != LATTICE_QR_LOGIN_STATE_CONFIRM_CODE)
		{
			g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no code is waiting to be confirmed");
			return FALSE;
		}
		params = json_object_new();
		json_object_set_int_member(params, "code", code);
		/* the daemon compares; a wrong one ends the attempt there and here */
		remote_tell(self, "qr.confirm", params);
		if (code != self->check_code)
		{
			local = g_error_new_literal(LATTICE_ERROR, LATTICE_ERROR_DENIED,
			                            "the codes do not match: start again");
			g_propagate_error(error, g_error_copy(local));
			fail(self, local);
			return FALSE;
		}
		return TRUE;
	}
	if (self->state != LATTICE_QR_LOGIN_STATE_CONFIRM_CODE || self->login == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_INVALID, "no code is waiting to be confirmed");
		return FALSE;
	}
	local = NULL;
	if (!matrix_qr_login_confirm_check_code(self->login, code, &local))
	{
		g_propagate_error(error, g_error_copy(local));
		fail(self, local);
		return FALSE;
	}
	run(self);
	return TRUE;
}

/**
 * lattice_qr_login_cancel:
 * @self: a #LatticeQrLogin
 *
 * Stops the attempt and tells the other device.  A new device that was
 * signing in is signed out again, on the server too.
 */
void
lattice_qr_login_cancel(
	LatticeQrLogin *self
){
	g_return_if_fail(LATTICE_IS_QR_LOGIN(self));
	if (self->state == LATTICE_QR_LOGIN_STATE_DONE || self->state == LATTICE_QR_LOGIN_STATE_FAILED)
		return;
	if (self->login != NULL)
		matrix_qr_login_cancel(self->login);
	if (self->id != NULL && self->task != NULL)
		remote_tell(self, "qr.cancel", json_object_new());
	g_clear_pointer(&self->payload, g_bytes_unref);
	g_clear_pointer(&self->modules, g_bytes_unref);
	g_cancellable_cancel(self->sign_in_cancel);
	fail(self, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
	/* signed in already, and importing the keys */
	undo_sign_in(self);
}

/* ── accessors ───────────────────────────────────────────────────────── */

/**
 * lattice_qr_login_get_is_new_device:
 * @self: a #LatticeQrLogin
 *
 * Returns: %TRUE on the device being signed in, %FALSE when linking
 */
gboolean
lattice_qr_login_get_is_new_device(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), FALSE);
	return self->new_device;
}

/**
 * lattice_qr_login_get_state:
 * @self: a #LatticeQrLogin
 *
 * Returns: where the attempt stands
 */
LatticeQrLoginState
lattice_qr_login_get_state(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), LATTICE_QR_LOGIN_STATE_FAILED);
	return self->state;
}

/**
 * lattice_qr_login_get_status_text:
 * @self: a #LatticeQrLogin
 *
 * Returns: (transfer none) (nullable): one plain-text line
 */
const gchar *
lattice_qr_login_get_status_text(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), NULL);
	return self->status;
}

/**
 * lattice_qr_login_get_qr_modules:
 * @self: a #LatticeQrLogin in state %LATTICE_QR_LOGIN_STATE_SHOWING
 * @width: (out): the side of the code, in modules
 *
 * The code to show, as lattice_qr_encode() modules (1 = dark).  It
 * carries a one-time secret: never save or log it; it is wiped when the
 * other device connected.
 *
 * Returns: (transfer full) (nullable): the modules, or %NULL
 */
GBytes *
lattice_qr_login_get_qr_modules(
	LatticeQrLogin *self,
	guint          *width
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), NULL);
	g_return_val_if_fail(width != NULL, NULL);
	*width = (self->modules != NULL) ? self->width : 0;
	return (self->modules != NULL) ? g_bytes_ref(self->modules) : NULL;
}

/**
 * lattice_qr_login_get_check_code:
 * @self: a #LatticeQrLogin
 *
 * Returns: the two-digit check code (10-99), or 0 before the devices connected
 */
guint
lattice_qr_login_get_check_code(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), 0);
	if (self->demo)
		return 42;
	return self->check_code;
}

/**
 * lattice_qr_login_get_user_code:
 * @self: a #LatticeQrLogin
 *
 * Returns: (transfer none) (nullable): the code the consent page shows
 *   (new device), or %NULL
 */
const gchar *
lattice_qr_login_get_user_code(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), NULL);
	return self->user_code;
}

/**
 * lattice_qr_login_get_verification_uri:
 * @self: a #LatticeQrLogin
 *
 * Returns: (transfer none) (nullable): the consent page (existing device), or %NULL
 */
const gchar *
lattice_qr_login_get_verification_uri(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), NULL);
	return self->verification_uri;
}

/**
 * lattice_qr_login_get_account:
 * @self: a #LatticeQrLogin
 *
 * Returns: (transfer none) (nullable): the account: the new one once a
 *   new device signed in, the linking one otherwise
 */
LatticeAccount *
lattice_qr_login_get_account(
	LatticeQrLogin *self
){
	g_return_val_if_fail(LATTICE_IS_QR_LOGIN(self), NULL);
	return self->account;
}

/* ── terminal rendering ──────────────────────────────────────────────── */

#define QUIET_ZONE (2)

static gboolean
dark_at(
	const guint8 *modules,
	guint         width,
	gint          x,
	gint          y
){
	if (x < 0 || y < 0 || (guint)x >= width || (guint)y >= width)
		return FALSE;
	return (modules[(gsize)y * width + (gsize)x] & 1) != 0;
}

/* the light border of the SVG code, in modules (the standard asks four) */
#define SVG_QUIET_ZONE (4)

/**
 * lattice_qr_login_render_svg:
 * @modules: lattice_qr_encode() modules
 * @width: their side
 *
 * The code as SVG for a web page: a white square with a four-module
 * quiet zone and one black path of the dark modules, colours as
 * attributes (no style, so a strict Content-Security-Policy allows it),
 * black on white whatever the page's theme so phones read it.  Only
 * numbers come from @modules.  It shows a one-time secret: free it with
 * lattice_secret_free(), which wipes it.
 *
 * Returns: (transfer full) (nullable): the markup, or %NULL for bad input
 */
gchar *
lattice_qr_login_render_svg(
	GBytes *modules,
	guint   width
){
	const guint8 *data;
	gsize size;
	GString *svg;
	guint side;
	guint x;
	guint y;

	if (modules == NULL || width == 0 || width > 512)
		return NULL;
	data = g_bytes_get_data(modules, &size);
	if (size < (gsize)width * width)
		return NULL;
	side = width + 2 * SVG_QUIET_ZONE;
	svg = g_string_sized_new((gsize)width * width * 4);
	g_string_append_printf(svg, "<svg xmlns=\"http://www.w3.org/2000/svg\" class=\"qr-code\" viewBox=\"0 0 %u %u\" "
	                            "shape-rendering=\"crispEdges\" role=\"img\" aria-label=\"QR code to scan\">"
	                            "<rect width=\"%u\" height=\"%u\" fill=\"#ffffff\"/><path fill=\"#000000\" d=\"",
	                       side, side, side, side);
	for (y = 0; y < width; y++)
	{
		for (x = 0; x < width; x++)
		{
			if (dark_at(data, width, (gint)x, (gint)y))
				g_string_append_printf(svg, "M%u %uh1v1h-1z", x + SVG_QUIET_ZONE, y + SVG_QUIET_ZONE);
		}
	}
	g_string_append(svg, "\"/></svg>");
	return g_string_free(svg, FALSE);
}

/**
 * lattice_qr_login_render_text:
 * @modules: lattice_qr_encode() modules
 * @width: their side
 *
 * The code as Unicode half blocks for a terminal: one line per two module
 * rows, one column per module, with a quiet zone, dark modules drawn as
 * the terminal's background ("light on dark": scanners accept the
 * inverted code too, and it keeps working on dark terminals).  The lines
 * show a one-time secret: free them with lattice_qr_login_free_text(),
 * which wipes them.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): the lines
 */
gchar **
lattice_qr_login_render_text(
	GBytes *modules,
	guint   width
){
	const guint8 *data;
	gsize size;
	GPtrArray *lines;
	gint side;
	gint x;
	gint y;

	if (modules == NULL || width == 0 || width > 512)
		return NULL;
	data = g_bytes_get_data(modules, &size);
	if (size < (gsize)width * width)
		return NULL;
	side = (gint)width + 2 * QUIET_ZONE;
	lines = g_ptr_array_new();
	for (y = 0; y < side; y += 2)
	{
		GString *line = g_string_sized_new((gsize)side * 3 + 1);

		for (x = 0; x < side; x++)
		{
			/* light (not dark) modules are drawn: the blocks are the light parts */
			gboolean top = !dark_at(data, width, x - QUIET_ZONE, y - QUIET_ZONE);
			gboolean bottom = (y + 1 < side) && !dark_at(data, width, x - QUIET_ZONE, y + 1 - QUIET_ZONE);

			if (top && bottom)
				g_string_append(line, "\xe2\x96\x88");       /* full block */
			else if (top)
				g_string_append(line, "\xe2\x96\x80");       /* upper half */
			else if (bottom)
				g_string_append(line, "\xe2\x96\x84");       /* lower half */
			else
				g_string_append_c(line, ' ');
		}
		g_ptr_array_add(lines, g_string_free(line, FALSE));
	}
	g_ptr_array_add(lines, NULL);
	return (gchar **)g_ptr_array_free(lines, FALSE);
}

/**
 * lattice_qr_login_free_text:
 * @lines: (nullable) (array zero-terminated=1) (transfer full): from
 *   lattice_qr_login_render_text()
 *
 * Wipes and frees the rendered lines.
 */
void
lattice_qr_login_free_text(
	gchar **lines
){
	gsize i;

	if (lines == NULL)
		return;
	for (i = 0; lines[i] != NULL; i++)
		matrix_secure_wipe(lines[i], strlen(lines[i]));
	g_strfreev(lines);
}

/* ── is it supported here? ───────────────────────────────────────────── */

static gpointer
read_supported(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)error;
	g_object_set_data(G_OBJECT(task), "lattice-supported", GINT_TO_POINTER(lattice_ipc_get_bool(reply, "supported")));
	return NULL;
}

static void
on_check_discovered(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	g_autoptr(GError) error = NULL;

	task = G_TASK(user_data);
	if (!matrix_login_oidc_discover_finish(MATRIX_LOGIN_OIDC(source), result, &error))
		g_task_return_boolean(task, FALSE);
	else
		g_task_return_boolean(task, matrix_login_oidc_supports_device_authorization(MATRIX_LOGIN_OIDC(source)));
	g_object_unref(task);
}

/**
 * lattice_account_check_qr_login_async: (finish-func check_qr_login_finish)
 * @self: a signed-in #LatticeAccount
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_check_qr_login_finish()
 * @user_data: data for @callback
 *
 * Whether "Link a new device" can work on this account's homeserver:
 * its OAuth 2.0 server offers the device authorization grant.
 */
void
lattice_account_check_qr_login_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	MatrixClient *client;
	g_autoptr(MatrixLoginOidc) oidc = NULL;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_check_qr_login_async, read_supported, NULL, cancellable,
	                                callback, user_data, "account.check_qr", NULL))
		return;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, lattice_account_check_qr_login_async);
	client = lattice_account_get_client_internal(self);
	if (client == NULL)
	{
		g_task_return_boolean(task, FALSE);
		g_object_unref(task);
		return;
	}
	oidc = matrix_login_oidc_new("http://127.0.0.1/", "lattice", "https://gitlab.com/zachpodbielniak/lattice");
	matrix_login_oidc_discover_async(oidc, matrix_client_get_http(client), cancellable, on_check_discovered, task);
}

/**
 * lattice_account_check_qr_login_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE to offer "Link a new device"
 */
gboolean
lattice_account_check_qr_login_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
		return g_task_propagate_boolean(G_TASK(result), error) &&
		       g_object_get_data(G_OBJECT(result), "lattice-supported") != NULL;
	return g_task_propagate_boolean(G_TASK(result), error);
}
