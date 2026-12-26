/* lattice-account-admin.c - account administration: email addresses, password, deactivation
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Everything here goes through matrix-glib's account management API
 * (matrix-account.h); lattice speaks no client-server API itself.
 *
 *   email addresses  GET /account/3pid, then adding one in two steps:
 *                    lattice_account_request_email_async() asks the
 *                    server to mail a link (a fresh client secret per
 *                    attempt, kept in memory only), the user clicks it,
 *                    lattice_account_confirm_email_async() adds the
 *                    address (user-interactive auth); removing one
 *   password         POST /account/password with user-interactive auth,
 *                    optionally signing every other session out
 *   deactivation     POST /account/deactivate with user-interactive auth;
 *                    the caller must pass the user id the user typed
 *                    (lattice_account_deactivation_confirmed()), else
 *                    nothing is sent.  Afterwards the account is signed
 *                    out here and its local data deleted.
 *
 * User-interactive auth works as in LatticeSecurityCenter: an operation
 * runs once without the password; when the server wants
 * m.login.password, the account manager's LatticeSecretPrompt asks
 * ("Confirm it is you") and the operation runs again.  The current
 * password, the new password and the email client secret are wiped
 * (matrix_secure_free_string()) as soon as the operation ends; none of
 * them ever reaches a log line, an error or a file.
 */

#include "lattice.h"
#include "account/lattice-account-private.h"
#include "ipc/lattice-remote-private.h"
#include "bridge/lattice-event-convert-private.h"

#include <string.h>

/* ── LatticeThirdPartyId ─────────────────────────────────────────────── */

/**
 * LatticeThirdPartyId:
 *
 * One email address (or phone number) bound to the account.
 */
struct _LatticeThirdPartyId
{
	GObject  parent_instance;

	gchar   *medium;
	gchar   *address;
	gint64   added_at;
	gint64   validated_at;
};

G_DEFINE_FINAL_TYPE(LatticeThirdPartyId, lattice_third_party_id, G_TYPE_OBJECT)

static void
lattice_third_party_id_finalize(
	GObject *object
){
	LatticeThirdPartyId *self;

	self = LATTICE_THIRD_PARTY_ID(object);
	g_free(self->medium);
	g_free(self->address);
	G_OBJECT_CLASS(lattice_third_party_id_parent_class)->finalize(object);
}

static void
lattice_third_party_id_class_init(
	LatticeThirdPartyIdClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = lattice_third_party_id_finalize;
}

static void
lattice_third_party_id_init(
	LatticeThirdPartyId *self
){
	(void)self;
}

/**
 * lattice_third_party_id_get_medium:
 * @self: a #LatticeThirdPartyId
 *
 * Returns: (transfer none): "email" or "msisdn"
 */
const gchar *
lattice_third_party_id_get_medium(
	LatticeThirdPartyId *self
){
	g_return_val_if_fail(LATTICE_IS_THIRD_PARTY_ID(self), NULL);
	return self->medium;
}

/**
 * lattice_third_party_id_get_address:
 * @self: a #LatticeThirdPartyId
 *
 * Returns: (transfer none): the address (cleaned plain text)
 */
const gchar *
lattice_third_party_id_get_address(
	LatticeThirdPartyId *self
){
	g_return_val_if_fail(LATTICE_IS_THIRD_PARTY_ID(self), NULL);
	return self->address;
}

/**
 * lattice_third_party_id_get_added_at:
 * @self: a #LatticeThirdPartyId
 *
 * Returns: when it was added (ms since the epoch), or 0
 */
gint64
lattice_third_party_id_get_added_at(
	LatticeThirdPartyId *self
){
	g_return_val_if_fail(LATTICE_IS_THIRD_PARTY_ID(self), 0);
	return self->added_at;
}

/**
 * lattice_third_party_id_get_validated_at:
 * @self: a #LatticeThirdPartyId
 *
 * Returns: when it was validated (ms since the epoch), or 0
 */
gint64
lattice_third_party_id_get_validated_at(
	LatticeThirdPartyId *self
){
	g_return_val_if_fail(LATTICE_IS_THIRD_PARTY_ID(self), 0);
	return self->validated_at;
}

/* ── the pending email address ───────────────────────────────────────── */

#define PENDING_EMAIL_KEY "lattice-admin-pending-email"

/*
 * PendingEmail:
 *
 * An address waiting for the user to click the link the server mailed:
 * the validation session id and its client secret (a bearer secret for
 * that session: memory only, wiped).
 */
typedef struct
{
	gchar *email;
	gchar *client_secret;
	gchar *sid;
	guint  attempt;
	guint  serial;    /* tells the answer for another address apart */
} PendingEmail;

static void
pending_email_free(
	gpointer data
){
	PendingEmail *pending;

	pending = data;
	g_free(pending->email);
	if (pending->client_secret != NULL)
		matrix_secure_free_string(pending->client_secret);
	g_free(pending->sid);
	g_free(pending);
}

/* ── one operation and its user-interactive auth ─────────────────────── */

typedef void (*AdminStep)(GTask *task);

typedef struct
{
	gchar     *password;       /* current password for UIA (wiped) */
	gboolean   uia_wanted;
	gboolean   uia_asked;
	AdminStep  step;           /* what runs (again) */
	gchar     *new_password;   /* wiped */
	gboolean   sign_out_others;
	gboolean   erase;
	gchar     *email;
	gchar     *medium;
	gchar     *address;
} AdminOp;

static void
admin_op_free(
	gpointer data
){
	AdminOp *op;

	op = data;
	if (op->password != NULL)
		matrix_secure_free_string(op->password);
	if (op->new_password != NULL)
		matrix_secure_free_string(op->new_password);
	g_free(op->email);
	g_free(op->medium);
	g_free(op->address);
	g_free(op);
}

/* The stage function: dummy always, the password once the user gave it. */
static JsonNode *
admin_stage(
	MatrixUia   *uia,
	const gchar *stage,
	gpointer     user_data
){
	GTask *task;
	AdminOp *op;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	if (g_strcmp0(stage, "m.login.dummy") == 0)
		return matrix_uia_build_dummy_auth(uia);
	if (g_strcmp0(stage, "m.login.password") == 0)
	{
		if (op->password != NULL)
			return matrix_uia_build_password_auth(uia,
			                                      lattice_account_get_user_id(g_task_get_source_object(task)),
			                                      op->password);
		op->uia_wanted = TRUE;
	}
	return NULL;
}

static void
on_admin_password(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	AdminOp *op;
	GError *error;
	gchar *password;

	task = G_TASK(user_data);
	op = g_task_get_task_data(task);
	error = NULL;
	password = lattice_secret_prompt_ask_passphrase_finish(LATTICE_SECRET_PROMPT(source), result, &error);
	if (password == NULL)
	{
		g_task_return_error(task, error != NULL ? error
		                                        : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
		g_object_unref(task);
		return;
	}
	op->password = g_strdup(password);
	lattice_secret_free(password);
	op->uia_wanted = FALSE;
	op->step(task);
}

/*
 * admin_fail:
 *
 * A step failed.  If the server wanted the password and the user was not
 * asked yet, ask (once) and run the step again; otherwise the operation
 * fails with @error.
 */
static void
admin_fail(
	GTask  *task,
	GError *error
){
	LatticeAccount *self;
	AdminOp *op;
	LatticeAccountManager *manager;
	LatticeSecretPrompt *prompt;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	manager = lattice_account_get_manager_internal(self);
	prompt = (manager != NULL) ? lattice_account_manager_get_secret_prompt_internal(manager) : NULL;
	if (op->uia_wanted && !op->uia_asked && prompt != NULL)
	{
		g_error_free(error);
		op->uia_asked = TRUE;
		lattice_secret_prompt_ask_passphrase_async(prompt, "Confirm it is you",
		                                           "Enter your current account password to continue.", FALSE,
		                                           g_task_get_cancellable(task), on_admin_password, task);
		return;
	}
	g_task_return_error(task, error);
	g_object_unref(task);
}

static void
admin_done(
	GTask *task
){
	g_task_return_boolean(task, TRUE);
	g_object_unref(task);
}

/* Common start; NULL (and @callback already answered) when signed out. */
static GTask *
admin_begin(
	LatticeAccount      *self,
	gpointer             tag,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, tag);
	g_task_set_task_data(task, g_new0(AdminOp, 1), admin_op_free);
	if (lattice_account_get_client_internal(self) == NULL || !lattice_account_get_signed_in(self))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "this account is not signed in");
		g_object_unref(task);
		return NULL;
	}
	return task;
}

/**
 * lattice_account_admin_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Completes lattice_account_request_email_async(),
 * lattice_account_confirm_email_async(),
 * lattice_account_remove_3pid_async(),
 * lattice_account_change_password_async() and
 * lattice_account_deactivate_async().  A user who cancels the password
 * prompt gets %G_IO_ERROR_CANCELLED.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_account_admin_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

/* Whether an address still waits, known with the answer. */
static gpointer
read_pending(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	(void)error;
	lattice_account_set_remote_email_pending_internal(LATTICE_ACCOUNT(g_task_get_source_object(task)),
	                                                  lattice_ipc_get_bool(reply, "pending"));
	return NULL;
}

/* The addresses the daemon listed, already cleaned there; again here. */
static gpointer
read_3pids(
	GTask       *task,
	JsonObject  *reply,
	GError     **error
){
	JsonArray *list = lattice_ipc_get_array(reply, "addresses");
	GListStore *store = g_list_store_new(LATTICE_TYPE_THIRD_PARTY_ID);
	guint i;

	(void)task;
	(void)error;
	for (i = 0; list != NULL && i < json_array_get_length(list); i++)
	{
		JsonNode *node = json_array_get_element(list, i);
		JsonObject *o = JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
		g_autoptr(LatticeThirdPartyId) id = NULL;

		if (o == NULL)
			continue;
		id = g_object_new(LATTICE_TYPE_THIRD_PARTY_ID, NULL);
		id->medium = lattice_convert_clean_line(lattice_ipc_get_string(o, "medium"), 16);
		id->address = lattice_convert_clean_line(lattice_ipc_get_string(o, "address"), 254);
		id->added_at = lattice_ipc_get_int(o, "added_at", 0);
		id->validated_at = lattice_ipc_get_int(o, "validated_at", 0);
		g_list_store_append(store, id);
	}
	return store;
}

/* ── listing ─────────────────────────────────────────────────────────── */

static void
on_3pids(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	g_autoptr(GListModel) list = NULL;
	GListStore *store;
	GError *error;
	guint i;

	task = G_TASK(user_data);
	error = NULL;
	list = matrix_client_get_3pids_finish(MATRIX_CLIENT(source), result, &error);
	if (list == NULL)
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	store = g_list_store_new(LATTICE_TYPE_THIRD_PARTY_ID);
	for (i = 0; i < g_list_model_get_n_items(list); i++)
	{
		g_autoptr(MatrixThirdPartyId) item = g_list_model_get_item(list, i);
		LatticeThirdPartyId *id;

		id = g_object_new(LATTICE_TYPE_THIRD_PARTY_ID, NULL);
		id->medium = lattice_convert_clean_line(matrix_third_party_id_get_medium(item), 16);
		id->address = lattice_convert_clean_line(matrix_third_party_id_get_address(item), 254);
		id->added_at = matrix_third_party_id_get_added_at(item);
		id->validated_at = matrix_third_party_id_get_validated_at(item);
		g_list_store_append(store, id);
		g_object_unref(id);
	}
	g_task_return_pointer(task, store, g_object_unref);
	g_object_unref(task);
}

/**
 * lattice_account_list_3pids_async: (finish-func list_3pids_finish)
 * @self: a signed-in #LatticeAccount
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_list_3pids_finish()
 * @user_data: data for @callback
 *
 * Reads the email addresses and phone numbers bound to the account.
 */
void
lattice_account_list_3pids_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_list_3pids_async, read_3pids, g_object_unref, cancellable, callback, user_data,
	                                "admin.addresses", NULL))
		return;
	task = admin_begin(self, lattice_account_list_3pids_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	matrix_client_get_3pids_async(lattice_account_get_client_internal(self), cancellable, on_3pids, task);
}

/**
 * lattice_account_list_3pids_finish:
 * @self: a #LatticeAccount
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): a #GListModel of #LatticeThirdPartyId
 */
GListModel *
lattice_account_list_3pids_finish(
	LatticeAccount  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/* ── adding an email address ─────────────────────────────────────────── */

/* A plausible address: one '@', no spaces or controls, bounded. */
static gboolean
valid_email(
	const gchar *email
){
	const gchar *at;
	const gchar *p;

	if (email == NULL || strlen(email) < 3 || strlen(email) > 254 || !g_utf8_validate(email, -1, NULL))
		return FALSE;
	at = strchr(email, '@');
	if (at == NULL || at == email || at[1] == '\0' || strchr(at + 1, '@') != NULL)
		return FALSE;
	for (p = email; *p != '\0'; p++)
		if ((guchar)*p <= ' ' || *p == 0x7f)
			return FALSE;
	return TRUE;
}

static void
on_email_token(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	LatticeAccount *self;
	PendingEmail *pending;
	gchar *sid;
	GError *error;

	task = G_TASK(user_data);
	self = g_task_get_source_object(task);
	error = NULL;
	sid = matrix_client_request_email_token_finish(MATRIX_CLIENT(source), result, &error);
	pending = g_object_get_data(G_OBJECT(self), PENDING_EMAIL_KEY);
	/* another address was asked for meanwhile: this answer is not its */
	if (pending != NULL && pending->serial != GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(task), PENDING_EMAIL_KEY)))
		pending = NULL;
	if (sid == NULL || pending == NULL)
	{
		/* a resend that failed leaves the link of the first mail good */
		if (pending != NULL && pending->sid == NULL)
			g_object_set_data(G_OBJECT(self), PENDING_EMAIL_KEY, NULL);
		g_free(sid);
		g_task_return_error(task, error != NULL ? error
		                                        : g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled"));
		g_object_unref(task);
		return;
	}
	g_free(pending->sid);
	pending->sid = sid;
	admin_done(task);
}

/**
 * lattice_account_request_email_async: (finish-func admin_finish)
 * @self: a signed-in #LatticeAccount
 * @email: the address to add
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_admin_finish()
 * @user_data: data for @callback
 *
 * First step of adding an email address: the homeserver mails a
 * validation link.  Once the user clicked it, call
 * lattice_account_confirm_email_async().  Asking again for the same
 * address resends the mail; when that fails the address keeps waiting,
 * and the link of the first mail still counts.
 */
void
lattice_account_request_email_async(
	LatticeAccount      *self,
	const gchar         *email,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	static gint serials = 0;
	GTask *task;
	PendingEmail *pending;
	GError *error;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_request_email_async, read_pending, NULL, cancellable, callback, user_data,
	                                "admin.request_email",
	                                "email", 's', email, NULL))
		return;
	task = admin_begin(self, lattice_account_request_email_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!valid_email(email))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "that is not an email address");
		g_object_unref(task);
		return;
	}
	/* the same address again: resend with the same session, next attempt */
	pending = g_object_get_data(G_OBJECT(self), PENDING_EMAIL_KEY);
	if (pending == NULL || g_ascii_strcasecmp(pending->email, email) != 0)
	{
		error = NULL;
		pending = g_new0(PendingEmail, 1);
		pending->email = g_strdup(email);
		pending->serial = g_atomic_int_add(&serials, 1) + 1;
		pending->client_secret = matrix_client_generate_client_secret(&error);
		if (pending->client_secret == NULL)
		{
			pending_email_free(pending);
			g_task_return_error(task, error);
			g_object_unref(task);
			return;
		}
		g_object_set_data_full(G_OBJECT(self), PENDING_EMAIL_KEY, pending, pending_email_free);
	}
	pending->attempt++;
	g_object_set_data(G_OBJECT(task), PENDING_EMAIL_KEY, GUINT_TO_POINTER(pending->serial));
	matrix_client_request_email_token_async(lattice_account_get_client_internal(self), pending->email,
	                                        pending->client_secret, pending->attempt, NULL, cancellable,
	                                        on_email_token, task);
}

/**
 * lattice_account_get_email_pending:
 * @self: a #LatticeAccount
 *
 * Returns: whether an address waits for lattice_account_confirm_email_async()
 */
gboolean
lattice_account_get_email_pending(
	LatticeAccount *self
){
	PendingEmail *pending;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (lattice_account_get_remote_internal(self) != NULL)
		return lattice_account_get_remote_email_pending_internal(self);
	pending = g_object_get_data(G_OBJECT(self), PENDING_EMAIL_KEY);
	return pending != NULL && pending->sid != NULL;
}

/**
 * lattice_account_cancel_email:
 * @self: a #LatticeAccount
 *
 * Forgets the address waiting for confirmation (its secret is wiped).
 */
void
lattice_account_cancel_email(
	LatticeAccount *self
){
	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_account_get_remote_internal(self) != NULL)
	{
		lattice_remote_account_tell(lattice_account_get_remote_internal(self), "admin.cancel_email", NULL);
		lattice_account_set_remote_email_pending_internal(self, FALSE);
		return;
	}
	g_object_set_data(G_OBJECT(self), PENDING_EMAIL_KEY, NULL);
}

static void confirm_email_step(GTask *task);

static void
on_email_added(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_add_3pid_finish(MATRIX_CLIENT(source), result, &error))
	{
		admin_fail(task, error);
		return;
	}
	g_object_set_data(G_OBJECT(g_task_get_source_object(task)), PENDING_EMAIL_KEY, NULL);
	admin_done(task);
}

static void
confirm_email_step(
	GTask *task
){
	LatticeAccount *self;
	PendingEmail *pending;

	self = g_task_get_source_object(task);
	pending = g_object_get_data(G_OBJECT(self), PENDING_EMAIL_KEY);
	if (pending == NULL || pending->sid == NULL || lattice_account_get_client_internal(self) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "no email address is waiting");
		g_object_unref(task);
		return;
	}
	matrix_client_add_3pid_async(lattice_account_get_client_internal(self), pending->client_secret, pending->sid,
	                             admin_stage, task, NULL, g_task_get_cancellable(task), on_email_added, task);
}

/**
 * lattice_account_confirm_email_async: (finish-func admin_finish)
 * @self: a signed-in #LatticeAccount
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_admin_finish()
 * @user_data: data for @callback
 *
 * Second step: adds the address requested with
 * lattice_account_request_email_async() after the user clicked the link
 * (the server refuses while it was not clicked; ask again later).  The
 * homeserver usually asks for the password.
 */
void
lattice_account_confirm_email_async(
	LatticeAccount      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	AdminOp *op;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_confirm_email_async, read_pending, NULL, cancellable, callback, user_data,
	                                "admin.confirm_email", NULL))
		return;
	task = admin_begin(self, lattice_account_confirm_email_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	op = g_task_get_task_data(task);
	op->step = confirm_email_step;
	confirm_email_step(task);
}

static void
on_3pid_removed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_delete_3pid_finish(MATRIX_CLIENT(source), result, &error))
	{
		g_task_return_error(task, error);
		g_object_unref(task);
		return;
	}
	admin_done(task);
}

/**
 * lattice_account_remove_3pid_async: (finish-func admin_finish)
 * @self: a signed-in #LatticeAccount
 * @medium: "email" or "msisdn"
 * @address: the address
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_admin_finish()
 * @user_data: data for @callback
 *
 * Unbinds an email address or phone number from the account.
 */
void
lattice_account_remove_3pid_async(
	LatticeAccount      *self,
	const gchar         *medium,
	const gchar         *address,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_remove_3pid_async, NULL, NULL, cancellable, callback, user_data,
	                                "admin.remove_address",
	                                "medium", 's', medium,
	                                "address", 's', address, NULL))
		return;
	task = admin_begin(self, lattice_account_remove_3pid_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if ((g_strcmp0(medium, "email") != 0 && g_strcmp0(medium, "msisdn") != 0) || address == NULL ||
	    *address == '\0' || strlen(address) > 254)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "not an address of this account");
		g_object_unref(task);
		return;
	}
	matrix_client_delete_3pid_async(lattice_account_get_client_internal(self), medium, address, cancellable,
	                                on_3pid_removed, task);
}

/* ── password ────────────────────────────────────────────────────────── */

static void change_password_step(GTask *task);

static void
on_password_changed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_change_password_finish(MATRIX_CLIENT(source), result, &error))
	{
		admin_fail(task, error);
		return;
	}
	admin_done(task);
}

static void
change_password_step(
	GTask *task
){
	LatticeAccount *self;
	AdminOp *op;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	if (lattice_account_get_client_internal(self) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return;
	}
	matrix_client_change_password_async(lattice_account_get_client_internal(self), op->new_password,
	                                    op->sign_out_others, admin_stage, task, NULL,
	                                    g_task_get_cancellable(task), on_password_changed, task);
}

/**
 * lattice_account_change_password_async: (finish-func admin_finish)
 * @self: a signed-in #LatticeAccount
 * @new_password: the new password (copied, then wiped when done)
 * @sign_out_others: also sign out every other session
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_admin_finish()
 * @user_data: data for @callback
 *
 * Changes the account password.  The current password is asked through
 * the account manager's #LatticeSecretPrompt when the server wants it
 * (it always does on Synapse).  This session stays signed in.
 */
void
lattice_account_change_password_async(
	LatticeAccount      *self,
	const gchar         *new_password,
	gboolean             sign_out_others,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	AdminOp *op;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_change_password_async, NULL, NULL, cancellable, callback, user_data,
	                                "admin.change_password",
	                                "password", 's', new_password,
	                                "sign_out_others", 'b', sign_out_others, NULL))
		return;
	task = admin_begin(self, lattice_account_change_password_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (new_password == NULL || *new_password == '\0' || strlen(new_password) > LATTICE_ACCOUNT_PASSWORD_MAX ||
	    !g_utf8_validate(new_password, -1, NULL))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_INVALID, "that password cannot be used");
		g_object_unref(task);
		return;
	}
	op = g_task_get_task_data(task);
	op->new_password = g_strdup(new_password);
	op->sign_out_others = sign_out_others;
	op->step = change_password_step;
	change_password_step(task);
}

/* ── deactivation ────────────────────────────────────────────────────── */

/**
 * lattice_account_deactivation_confirmed:
 * @self: a #LatticeAccount
 * @typed: (nullable): what the user typed to confirm
 *
 * The confirmation rule for deactivating: the user typed the full user
 * id (`@alice:example.org`) exactly, surrounding blanks ignored.  Frontends
 * use it to enable their button; lattice_account_deactivate_async()
 * checks it again.
 *
 * Returns: %TRUE when @typed confirms deactivating this account
 */
gboolean
lattice_account_deactivation_confirmed(
	LatticeAccount *self,
	const gchar    *typed
){
	g_autofree gchar *copy = NULL;

	g_return_val_if_fail(LATTICE_IS_ACCOUNT(self), FALSE);
	if (typed == NULL || lattice_account_get_user_id(self) == NULL)
		return FALSE;
	copy = g_strstrip(g_strdup(typed));
	return g_strcmp0(copy, lattice_account_get_user_id(self)) == 0;
}

static void
on_deactivated_signed_out(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;

	task = G_TASK(user_data);
	(void)lattice_account_logout_finish(LATTICE_ACCOUNT(source), result, NULL);
	admin_done(task);
}

static void
on_deactivated(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GTask *task;
	GError *error;

	task = G_TASK(user_data);
	error = NULL;
	if (!matrix_client_deactivate_account_finish(MATRIX_CLIENT(source), result, &error))
	{
		admin_fail(task, error);
		return;
	}
	/* the account is gone on the server: sign out here and delete its data */
	lattice_account_logout_async(g_task_get_source_object(task), TRUE, NULL, on_deactivated_signed_out, task);
}

static void
deactivate_step(
	GTask *task
){
	LatticeAccount *self;
	AdminOp *op;

	self = g_task_get_source_object(task);
	op = g_task_get_task_data(task);
	if (lattice_account_get_client_internal(self) == NULL)
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_FAILED, "%s", lattice_account_describe_no_client_internal(self));
		g_object_unref(task);
		return;
	}
	matrix_client_deactivate_account_async(lattice_account_get_client_internal(self), op->erase, TRUE, admin_stage,
	                                       task, NULL, g_task_get_cancellable(task), on_deactivated, task);
}

/**
 * lattice_account_deactivate_async: (finish-func admin_finish)
 * @self: a signed-in #LatticeAccount
 * @confirmation: (nullable): what the user typed: must be the user id
 *   (see lattice_account_deactivation_confirmed())
 * @erase: also ask the server to erase the account's messages (GDPR erasure)
 * @cancellable: (nullable): a #GCancellable
 * @callback: completed with lattice_account_admin_finish()
 * @user_data: data for @callback
 *
 * Deactivates the account for good: nobody can sign in to it again and
 * its user id cannot be registered again.  Without the typed
 * confirmation nothing is sent and the call fails with
 * %LATTICE_ERROR_NEEDS_CONFIRMATION.  The password is asked through the
 * #LatticeSecretPrompt.  On success the account is signed out here and
 * its local data (store, media cache, keys) deleted.
 */
void
lattice_account_deactivate_async(
	LatticeAccount      *self,
	const gchar         *confirmation,
	gboolean             erase,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	AdminOp *op;

	g_return_if_fail(LATTICE_IS_ACCOUNT(self));
	if (lattice_remote_ask_internal(self, self, lattice_account_deactivate_async, NULL, NULL, cancellable, callback, user_data,
	                                "admin.deactivate",
	                                "confirmation", 's', confirmation,
	                                "erase", 'b', erase, NULL))
		return;
	task = admin_begin(self, lattice_account_deactivate_async, cancellable, callback, user_data);
	if (task == NULL)
		return;
	if (!lattice_account_deactivation_confirmed(self, confirmation))
	{
		g_task_return_new_error(task, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION,
		                        "type your full user id to confirm deactivating the account");
		g_object_unref(task);
		return;
	}
	op = g_task_get_task_data(task);
	op->erase = erase;
	op->step = deactivate_step;
	deactivate_step(task);
}
