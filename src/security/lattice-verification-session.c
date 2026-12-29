/* lattice-verification-session.c - one interactive verification (SAS emoji, decimals, QR)
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A LatticeVerificationSession wraps matrix-glib's MatrixVerificationRequest
 * (to-device or in-room) so frontends never see a matrix-glib type, and
 * adds what the user reads: a title, a status line for every state, the
 * emoji with their English names, the decimals, the reason a flow was
 * cancelled, and the QR code as a module bitmap (lattice-qr.c).  Every
 * protocol decision stays in matrix-glib; nothing here marks anything
 * verified.
 *
 * The demo account (lattice --demo, screenshots) builds sessions without
 * a request; they hold a fixed state and fixed emoji so the dialogs can
 * be drawn offline.
 */

#include "lattice.h"
#include "ipc/lattice-remote-private.h"
#include "security/lattice-security-private.h"
#include "render/lattice-rich-text-private.h"

#include <string.h>

/**
 * LatticeVerificationSession:
 *
 * One verification flow with another session or user.
 */
struct _LatticeVerificationSession
{
	GObject                    parent_instance;

	MatrixVerificationRequest *request;     /* NULL for a demo session */
	gchar                     *own_user_id;
	gchar                     *other_user;
	gchar                     *other_device;
	gchar                     *other_name;  /* display name, cleaned */
	gchar                     *room_id;
	gchar                     *title;
	gchar                     *cancel_reason;
	gboolean                   incoming;
	gboolean                   local_only;  /* verifying someone else stays on this session */
	gboolean                   refused;     /* its unencrypted answers are dropped */
	gulong                     state_id;
	gulong                     refused_id;

	/* a verification the daemon runs: @id is set, and the last it said */
	gchar                     *id;
	LatticeAccount            *account;     /* weak */
	LatticeVerificationState   remote_state;
	gboolean                   has_sas;
	guint8                     emoji[7];
	guint                      decimals[3];
	GBytes                    *qr;          /* the code's payload, or NULL */
	gboolean                   can_scan;

	/* the demo session */
	LatticeVerificationState   demo_state;
	guint8                     demo_emoji[7];
};

G_DEFINE_FINAL_TYPE(LatticeVerificationSession, lattice_verification_session, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_STATE,
	PROP_OTHER_USER_ID,
	PROP_OTHER_DEVICE_ID,
	PROP_INCOMING,
	PROP_TITLE,
	N_PROPS
};

static GParamSpec *props[N_PROPS];

static const GEnumValue state_values[] = {
	{ LATTICE_VERIFICATION_STATE_REQUESTED, "LATTICE_VERIFICATION_STATE_REQUESTED", "requested" },
	{ LATTICE_VERIFICATION_STATE_READY, "LATTICE_VERIFICATION_STATE_READY", "ready" },
	{ LATTICE_VERIFICATION_STATE_STARTED, "LATTICE_VERIFICATION_STATE_STARTED", "started" },
	{ LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED, "LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED", "keys-exchanged" },
	{ LATTICE_VERIFICATION_STATE_CONFIRMED, "LATTICE_VERIFICATION_STATE_CONFIRMED", "confirmed" },
	{ LATTICE_VERIFICATION_STATE_DONE, "LATTICE_VERIFICATION_STATE_DONE", "done" },
	{ LATTICE_VERIFICATION_STATE_CANCELLED, "LATTICE_VERIFICATION_STATE_CANCELLED", "cancelled" },
	{ LATTICE_VERIFICATION_STATE_RECIPROCATED, "LATTICE_VERIFICATION_STATE_RECIPROCATED", "reciprocated" },
	{ 0, NULL, NULL }
};

/**
 * lattice_verification_state_get_type:
 *
 * Returns: the #GType of #LatticeVerificationState
 */
GType
lattice_verification_state_get_type(void)
{
	static gsize id = 0;

	if (g_once_init_enter(&id))
		g_once_init_leave(&id, g_enum_register_static(g_intern_static_string("LatticeVerificationState"),
		                                              state_values));
	return (GType)id;
}

/* ── GObject ─────────────────────────────────────────────────────────── */

static void
lattice_verification_session_dispose(
	GObject *object
){
	LatticeVerificationSession *self;

	self = LATTICE_VERIFICATION_SESSION(object);
	if (self->request != NULL)
	{
		g_clear_signal_handler(&self->state_id, self->request);
		g_clear_signal_handler(&self->refused_id, self->request);
		g_clear_object(&self->request);
	}
	G_OBJECT_CLASS(lattice_verification_session_parent_class)->dispose(object);
}

static void
lattice_verification_session_finalize(
	GObject *object
){
	LatticeVerificationSession *self;

	self = LATTICE_VERIFICATION_SESSION(object);
	g_clear_weak_pointer(&self->account);
	g_clear_pointer(&self->qr, g_bytes_unref);
	g_free(self->id);
	g_free(self->own_user_id);
	g_free(self->other_user);
	g_free(self->other_device);
	g_free(self->other_name);
	g_free(self->room_id);
	g_free(self->title);
	g_free(self->cancel_reason);
	G_OBJECT_CLASS(lattice_verification_session_parent_class)->finalize(object);
}

static void
lattice_verification_session_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	LatticeVerificationSession *self;

	self = LATTICE_VERIFICATION_SESSION(object);
	switch (prop_id)
	{
	case PROP_STATE:
		g_value_set_enum(value, lattice_verification_session_get_state(self));
		break;
	case PROP_OTHER_USER_ID:
		g_value_set_string(value, self->other_user);
		break;
	case PROP_OTHER_DEVICE_ID:
		g_value_set_string(value, lattice_verification_session_get_other_device_id(self));
		break;
	case PROP_INCOMING:
		g_value_set_boolean(value, self->incoming);
		break;
	case PROP_TITLE:
		g_value_set_string(value, self->title);
		break;
	default:
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
	}
}

static void
lattice_verification_session_class_init(
	LatticeVerificationSessionClass *klass
){
	GObjectClass *object_class;
	const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY;

	object_class = G_OBJECT_CLASS(klass);
	object_class->dispose = lattice_verification_session_dispose;
	object_class->finalize = lattice_verification_session_finalize;
	object_class->get_property = lattice_verification_session_get_property;

	/**
	 * LatticeVerificationSession:state:
	 *
	 * Where the flow stands; frontends redraw on its notify.
	 */
	props[PROP_STATE] = g_param_spec_enum("state", NULL, NULL, LATTICE_TYPE_VERIFICATION_STATE,
	                                      LATTICE_VERIFICATION_STATE_REQUESTED, ro);
	/**
	 * LatticeVerificationSession:other-user-id:
	 *
	 * The user on the other side (the own user id when verifying another
	 * session of one's own).
	 */
	props[PROP_OTHER_USER_ID] = g_param_spec_string("other-user-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeVerificationSession:other-device-id:
	 *
	 * The other session's device id, once known.
	 */
	props[PROP_OTHER_DEVICE_ID] = g_param_spec_string("other-device-id", NULL, NULL, NULL, ro);
	/**
	 * LatticeVerificationSession:incoming:
	 *
	 * Whether the other side asked.
	 */
	props[PROP_INCOMING] = g_param_spec_boolean("incoming", NULL, NULL, FALSE, ro);
	/**
	 * LatticeVerificationSession:title:
	 *
	 * The dialog's title ("Verify this session", "Verify Bob"), plain text.
	 */
	props[PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL, ro);
	g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
lattice_verification_session_init(
	LatticeVerificationSession *self
){
	self->demo_state = LATTICE_VERIFICATION_STATE_REQUESTED;
}

/* ── construction ────────────────────────────────────────────────────── */

/* The cancel reason the user reads, from the spec's cancel code. */
static gchar *
describe_cancel(
	const gchar *code,
	const gchar *reason
){
	static const struct
	{
		const gchar *code;
		const gchar *text;
	} known[] = {
		{ "m.user", "It was cancelled" },
		{ "m.timeout", "It took too long and timed out" },
		{ "m.mismatched_sas", "The emoji did not match" },
		{ "m.key_mismatch", "The keys did not match: do not trust this session" },
		{ "m.user_mismatch", "A different user answered" },
		{ "m.unknown_method", "The other session does not support a common method" },
		{ "m.unexpected_message", "The other session sent something unexpected" },
		{ "m.invalid_message", "The other session sent an invalid message" },
		{ "m.accepted", "It was accepted on another of your sessions" },
		{ "m.unknown_transaction", "The QR code belongs to another verification" },
		{ "m.mismatched_commitment", "The keys did not match: do not trust this session" },
	};
	guint i;

	for (i = 0; code != NULL && i < G_N_ELEMENTS(known); i++)
		if (g_strcmp0(code, known[i].code) == 0)
			return g_strdup(known[i].text);
	if (reason != NULL && *reason != '\0')
	{
		g_autofree gchar *valid = g_utf8_make_valid(reason, -1);
		gchar *clean = lattice_rich_strip_controls(valid, -1);

		if (g_utf8_strlen(clean, -1) > 120)
		{
			gchar *cut = g_utf8_substring(clean, 0, 120);

			g_free(clean);
			clean = cut;
		}
		return clean;
	}
	return g_strdup("It was cancelled");
}

static void
on_request_state(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeVerificationSession *self;

	self = LATTICE_VERIFICATION_SESSION(user_data);
	if (matrix_verification_request_get_state(self->request) == MATRIX_VERIFICATION_STATE_CANCELLED &&
	    self->cancel_reason == NULL)
		self->cancel_reason = describe_cancel(matrix_verification_request_get_cancel_code(self->request),
		                                      matrix_verification_request_get_cancel_reason(self->request));
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_OTHER_DEVICE_ID]);
}

/* The other side answers without encryption and is not heard, or is after
 * all: another status line, in the same state. */
static void
on_request_refused(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	LatticeVerificationSession *self;

	self = LATTICE_VERIFICATION_SESSION(user_data);
	self->refused = matrix_verification_request_get_plaintext_refused(self->request);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

static gchar *
clean_name(
	const gchar *name,
	const gchar *fallback
){
	g_autofree gchar *valid = NULL;

	if (name == NULL || *name == '\0')
		return g_strdup(fallback);
	valid = g_utf8_make_valid(name, -1);
	return lattice_rich_strip_controls(valid, -1);
}

static void
set_title(
	LatticeVerificationSession *self
){
	g_free(self->title);
	if (g_strcmp0(self->own_user_id, self->other_user) == 0)
		self->title = g_strdup(self->incoming ? "Verify this session" : "Verify your other session");
	else
		self->title = g_strdup_printf("Verify %s", self->other_name);
}

/*
 * lattice_verification_session_new_internal:
 *
 * Wraps @request (a ref is taken).  @other_name is the other user's
 * display name (untrusted; cleaned), or NULL.
 */
LatticeVerificationSession *
lattice_verification_session_new_internal(
	MatrixVerificationRequest *request,
	const gchar               *own_user_id,
	const gchar               *other_name
){
	LatticeVerificationSession *self;

	self = g_object_new(LATTICE_TYPE_VERIFICATION_SESSION, NULL);
	self->request = g_object_ref(request);
	self->own_user_id = g_strdup(own_user_id);
	self->other_user = g_strdup(matrix_verification_request_get_other_user_id(request));
	self->other_name = clean_name(other_name, self->other_user);
	self->room_id = g_strdup(matrix_verification_request_get_room_id(request));
	self->incoming = !matrix_verification_request_is_we_started(request);
	set_title(self);
	self->state_id = g_signal_connect(request, "notify::state", G_CALLBACK(on_request_state), self);
	self->refused = matrix_verification_request_get_plaintext_refused(request);
	self->refused_id = g_signal_connect(request, "notify::plaintext-refused", G_CALLBACK(on_request_refused), self);
	return self;
}

/*
 * lattice_verification_session_new_demo_internal:
 *
 * An offline session for the demo account: fixed emoji, a fixed state.
 */
LatticeVerificationSession *
lattice_verification_session_new_demo_internal(
	const gchar              *own_user_id,
	const gchar              *other_user,
	const gchar              *other_device,
	const gchar              *other_name,
	gboolean                  incoming,
	LatticeVerificationState  state
){
	LatticeVerificationSession *self;
	static const guint8 emoji[7] = { 3, 12, 26, 33, 41, 50, 59 };

	self = g_object_new(LATTICE_TYPE_VERIFICATION_SESSION, NULL);
	self->own_user_id = g_strdup(own_user_id);
	self->other_user = g_strdup(other_user);
	self->other_device = g_strdup(other_device);
	self->other_name = clean_name(other_name, other_user);
	self->incoming = incoming;
	self->demo_state = state;
	memcpy(self->demo_emoji, emoji, sizeof emoji);
	set_title(self);
	return self;
}

/* Moves a demo session (offline only). */
static void
demo_move(
	LatticeVerificationSession *self,
	LatticeVerificationState    state
){
	self->demo_state = state;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

/*
 * lattice_verification_session_get_request_internal:
 *
 * The wrapped request, or NULL (demo).
 */
MatrixVerificationRequest *
lattice_verification_session_get_request_internal(
	LatticeVerificationSession *self
){
	return self->request;
}

static gboolean emoji_indices(LatticeVerificationSession *self, guint8 *indices);

/* ── a verification the daemon runs ──────────────────────────────────── */

LatticeVerificationSession *
lattice_verification_session_new_remote_internal(
	LatticeAccount *account,
	const gchar    *id,
	const gchar    *own_user_id,
	const gchar    *other_user,
	const gchar    *other_device
){
	LatticeVerificationSession *self;

	self = g_object_new(LATTICE_TYPE_VERIFICATION_SESSION, NULL);
	g_set_weak_pointer(&self->account, account);
	self->id = g_strdup(id);
	self->own_user_id = g_strdup(own_user_id);
	self->other_user = g_strdup(other_user);
	self->other_device = g_strdup(other_device);
	self->other_name = clean_name(NULL, other_user);
	self->remote_state = LATTICE_VERIFICATION_STATE_REQUESTED;
	set_title(self);
	return self;
}

const gchar *
lattice_verification_session_get_id_internal(
	LatticeVerificationSession *self
){
	return self->id;
}

/* What the user did, to the daemon.  What came of it is the next state;
 * a refusal is the account's ::action-failed. */
static gboolean
remote_act(
	LatticeVerificationSession  *self,
	const gchar                 *action,
	GBytes                      *payload,
	GError                     **error
){
	LatticeRemoteAccount *remote;
	JsonObject *params;

	remote = self->account != NULL ? lattice_account_get_remote_internal(self->account) : NULL;
	if (remote == NULL || lattice_verification_session_is_finished(self))
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "this verification is over");
		return FALSE;
	}
	params = json_object_new();
	lattice_ipc_set_string(params, "id", self->id);
	lattice_ipc_set_string(params, "action", action);
	if (payload != NULL)
	{
		gsize length;
		const guchar *data = g_bytes_get_data(payload, &length);
		g_autofree gchar *text = g_base64_encode(data != NULL ? data : (const guchar *)"", length);

		lattice_ipc_set_string(params, "payload", text);
	}
	lattice_remote_account_tell(remote, "security.session", params);
	return TRUE;
}

/* Everything a client's dialog shows; the texts are made there again. */
JsonObject *
lattice_verification_session_to_json_internal(
	LatticeVerificationSession *self
){
	JsonObject *object = json_object_new();
	guint8 indices[7];
	guint decimals[3];
	guint i;

	lattice_ipc_set_enum(object, "state", LATTICE_TYPE_VERIFICATION_STATE,
	                     (gint)lattice_verification_session_get_state(self));
	lattice_ipc_set_string(object, "user_id", self->other_user);
	lattice_ipc_set_string(object, "device_id", lattice_verification_session_get_other_device_id(self));
	lattice_ipc_set_string(object, "name", self->other_name);
	lattice_ipc_set_string(object, "room", self->room_id);
	lattice_ipc_set_string(object, "cancel_reason", self->cancel_reason);
	json_object_set_boolean_member(object, "incoming", self->incoming);
	json_object_set_boolean_member(object, "local_only", self->local_only);
	json_object_set_boolean_member(object, "refused", self->refused);
	json_object_set_boolean_member(object, "can_scan", lattice_verification_session_can_scan_qr(self));
	if (emoji_indices(self, indices) &&
	    lattice_verification_session_get_decimals(self, &decimals[0], &decimals[1], &decimals[2]))
	{
		JsonArray *emoji = json_array_new();
		JsonArray *numbers = json_array_new();

		for (i = 0; i < G_N_ELEMENTS(indices); i++)
			json_array_add_int_element(emoji, indices[i]);
		for (i = 0; i < G_N_ELEMENTS(decimals); i++)
			json_array_add_int_element(numbers, decimals[i]);
		json_object_set_array_member(object, "emoji", emoji);
		json_object_set_array_member(object, "decimals", numbers);
	}
	if (self->request != NULL && lattice_verification_session_can_show_qr(self))
	{
		g_autoptr(MatrixQrCode) code = matrix_verification_request_get_qr_code(self->request, NULL);
		g_autoptr(GBytes) payload = code != NULL ? matrix_qr_code_encode(code) : NULL;

		if (payload != NULL)
		{
			gsize length;
			const guchar *data = g_bytes_get_data(payload, &length);
			g_autofree gchar *text = g_base64_encode(data, length);

			lattice_ipc_set_string(object, "qr", text);
		}
	}
	return object;
}

/* The integers of @name into @out; FALSE unless there are exactly @n, all
 * from 0 to @max. */
static gboolean
read_numbers(
	JsonObject  *object,
	const gchar *name,
	guint       *out,
	guint        n,
	gint64       max
){
	JsonArray *array = lattice_ipc_get_array(object, name);
	guint i;

	if (array == NULL || json_array_get_length(array) != n)
		return FALSE;
	for (i = 0; i < n; i++)
	{
		JsonNode *node = json_array_get_element(array, i);
		gint64 value = JSON_NODE_HOLDS_VALUE(node) ? json_node_get_int(node) : -1;

		if (value < 0 || value > max)
			return FALSE;
		out[i] = (guint)value;
	}
	return TRUE;
}

void
lattice_verification_session_apply_json_internal(
	LatticeVerificationSession *self,
	JsonObject                 *object
){
	const gchar *text;
	guint indices[7];
	guint i;

	self->remote_state = (LatticeVerificationState)lattice_ipc_get_enum(object, "state", LATTICE_TYPE_VERIFICATION_STATE,
	                                                                    LATTICE_VERIFICATION_STATE_CANCELLED);
	self->incoming = lattice_ipc_get_bool(object, "incoming");
	self->local_only = lattice_ipc_get_bool(object, "local_only");
	self->refused = lattice_ipc_get_bool(object, "refused");
	self->can_scan = lattice_ipc_get_bool(object, "can_scan");
	g_free(self->other_device);
	self->other_device = g_strdup(lattice_ipc_get_string(object, "device_id"));
	g_free(self->other_name);
	self->other_name = clean_name(lattice_ipc_get_string(object, "name"), self->other_user);
	g_free(self->room_id);
	self->room_id = g_strdup(lattice_ipc_get_string(object, "room"));
	g_free(self->cancel_reason);
	self->cancel_reason = g_strdup(lattice_ipc_get_string(object, "cancel_reason"));
	self->has_sas = read_numbers(object, "emoji", indices, G_N_ELEMENTS(indices), 63) &&
	                read_numbers(object, "decimals", self->decimals, G_N_ELEMENTS(self->decimals), 9999);
	for (i = 0; self->has_sas && i < G_N_ELEMENTS(indices); i++)
		self->emoji[i] = (guint8)indices[i];
	g_clear_pointer(&self->qr, g_bytes_unref);
	text = lattice_ipc_get_string(object, "qr");
	if (text != NULL && lattice_qr_is_supported())
	{
		gsize length = 0;
		guchar *data = g_base64_decode(text, &length);

		self->qr = g_bytes_new_take(data, length);
	}
	set_title(self);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_OTHER_DEVICE_ID]);
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

void
lattice_verification_session_fail_internal(
	LatticeVerificationSession *self,
	const gchar                *reason
){
	if (lattice_verification_session_is_finished(self))
		return;
	g_free(self->cancel_reason);
	self->cancel_reason = g_strdup(reason);
	self->remote_state = LATTICE_VERIFICATION_STATE_CANCELLED;
	g_object_notify_by_pspec(G_OBJECT(self), props[PROP_STATE]);
}

/* ── public API ──────────────────────────────────────────────────────── */

/**
 * lattice_verification_session_get_state:
 * @self: a #LatticeVerificationSession
 *
 * Returns: where the flow stands
 */
LatticeVerificationState
lattice_verification_session_get_state(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), LATTICE_VERIFICATION_STATE_CANCELLED);
	if (self->id != NULL)
		return self->remote_state;
	if (self->request == NULL)
		return self->demo_state;
	/* the two enums are value-for-value the same, by construction */
	switch (matrix_verification_request_get_state(self->request))
	{
	case MATRIX_VERIFICATION_STATE_REQUESTED:
		return LATTICE_VERIFICATION_STATE_REQUESTED;
	case MATRIX_VERIFICATION_STATE_READY:
		return LATTICE_VERIFICATION_STATE_READY;
	case MATRIX_VERIFICATION_STATE_STARTED:
		return LATTICE_VERIFICATION_STATE_STARTED;
	case MATRIX_VERIFICATION_STATE_KEYS_EXCHANGED:
		return LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED;
	case MATRIX_VERIFICATION_STATE_CONFIRMED:
		return LATTICE_VERIFICATION_STATE_CONFIRMED;
	case MATRIX_VERIFICATION_STATE_DONE:
		return LATTICE_VERIFICATION_STATE_DONE;
	case MATRIX_VERIFICATION_STATE_RECIPROCATED:
		return LATTICE_VERIFICATION_STATE_RECIPROCATED;
	case MATRIX_VERIFICATION_STATE_CANCELLED:
	default:
		return LATTICE_VERIFICATION_STATE_CANCELLED;
	}
}

/**
 * lattice_verification_session_get_other_user_id:
 * @self: a #LatticeVerificationSession
 *
 * Returns: the user on the other side
 */
const gchar *
lattice_verification_session_get_other_user_id(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	return self->other_user;
}

/**
 * lattice_verification_session_get_other_device_id:
 * @self: a #LatticeVerificationSession
 *
 * Returns: (nullable): the other session's device id, once known
 */
const gchar *
lattice_verification_session_get_other_device_id(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	if (self->request != NULL)
		return matrix_verification_request_get_other_device_id(self->request);
	return self->other_device;
}

/**
 * lattice_verification_session_get_room_id:
 * @self: a #LatticeVerificationSession
 *
 * Returns: (nullable): the room of an in-room verification, else %NULL
 */
const gchar *
lattice_verification_session_get_room_id(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	return self->room_id;
}

/**
 * lattice_verification_session_get_incoming:
 * @self: a #LatticeVerificationSession
 *
 * Returns: whether the other side asked
 */
gboolean
lattice_verification_session_get_incoming(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	return self->incoming;
}

/**
 * lattice_verification_session_get_is_self:
 * @self: a #LatticeVerificationSession
 *
 * Returns: whether this verifies another session of the user's own
 */
gboolean
lattice_verification_session_get_is_self(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	return g_strcmp0(self->own_user_id, self->other_user) == 0;
}

/**
 * lattice_verification_session_is_finished:
 * @self: a #LatticeVerificationSession
 *
 * Returns: whether the flow is done or cancelled
 */
gboolean
lattice_verification_session_is_finished(
	LatticeVerificationSession *self
){
	LatticeVerificationState state;

	state = lattice_verification_session_get_state(self);
	return state == LATTICE_VERIFICATION_STATE_DONE || state == LATTICE_VERIFICATION_STATE_CANCELLED;
}

/**
 * lattice_verification_session_get_title:
 * @self: a #LatticeVerificationSession
 *
 * Returns: the dialog title, plain text
 */
const gchar *
lattice_verification_session_get_title(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	return self->title;
}

/**
 * lattice_verification_session_dup_status_text:
 * @self: a #LatticeVerificationSession
 *
 * What the user should read now: what is happening and what to do, one
 * or two sentences of plain text.
 *
 * Returns: (transfer full): the status line
 */
gchar *
lattice_verification_session_dup_status_text(
	LatticeVerificationSession *self
){
	gboolean own;

	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	own = lattice_verification_session_get_is_self(self);
	/* waiting on would be waiting for nothing */
	if (self->refused && !lattice_verification_session_is_finished(self))
		return own ? g_strdup("Your other session answers without encryption, as Element does, and lattice does not "
		                      "take that. Cancel, and enter your recovery key on the session that is not verified "
		                      "yet. To compare emoji with Element instead, turn on security.verify_unencrypted, or "
		                      "list your own Matrix ID in security.verify_unencrypted_users, and start again.")
		           : g_strdup_printf("%s answers without encryption, as Element does, and lattice does not take "
		                             "that. Cancel, and verify them from an encrypted chat. To go on this way "
		                             "instead, turn on security.verify_unencrypted, or list their Matrix ID in "
		                             "security.verify_unencrypted_users, and start again.", self->other_name);
	switch (lattice_verification_session_get_state(self))
	{
	case LATTICE_VERIFICATION_STATE_REQUESTED:
		if (self->incoming)
			return own ? g_strdup("Another of your sessions wants to verify this one. Accept only if you "
			                      "started this yourself.")
			           : g_strdup_printf("%s wants to verify you. Accept to compare emoji.", self->other_name);
		return own ? g_strdup("Waiting for your other session to accept. Open it and accept the request.")
		           : g_strdup_printf("Waiting for %s to accept\xe2\x80\xa6", self->other_name);
	case LATTICE_VERIFICATION_STATE_READY:
		return g_strdup("Both sides are ready. Compare emoji to continue.");
	case LATTICE_VERIFICATION_STATE_STARTED:
		return g_strdup("Exchanging keys\xe2\x80\xa6");
	case LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED:
		return own ? g_strdup("Check that your other session shows the same emoji, in the same order.")
		           : g_strdup_printf("Check that %s sees the same emoji, in the same order. Compare in person or "
		                             "over a call you trust.", self->other_name);
	case LATTICE_VERIFICATION_STATE_CONFIRMED:
		return g_strdup("Waiting for the other side to confirm\xe2\x80\xa6");
	case LATTICE_VERIFICATION_STATE_RECIPROCATED:
		return g_strdup("The other session scanned your code. Confirm only if it reported success.");
	case LATTICE_VERIFICATION_STATE_DONE:
		if (own)
			return g_strdup("Verified. This session and your other session trust each other.");
		/* without the user-signing key the verification is not
		 * published: the other side and your other sessions do not
		 * learn of it from here */
		if (self->local_only)
			return g_strdup_printf("Verified on this session: messages from %s are marked as trusted here. This "
			                       "session does not hold your cross-signing keys, so the verification is not "
			                       "shared with your other sessions; verify this session with one of them, or "
			                       "enter your recovery key, then verify %s again. %s verifies you on their "
			                       "side on their own.", self->other_name, self->other_name, self->other_name);
		return g_strdup_printf("Verified. Messages from %s are now marked as trusted. %s verifies you on their "
		                       "side on their own.", self->other_name, self->other_name);
	case LATTICE_VERIFICATION_STATE_CANCELLED:
	default:
		return g_strdup_printf("Verification cancelled: %s.",
		                       self->cancel_reason != NULL ? self->cancel_reason : "it was cancelled");
	}
}

/*
 * lattice_verification_session_set_can_publish_internal:
 *
 * Whether this session holds the cross-signing keys, so that verifying
 * another user is signed and published (the security center knows).
 * Without them the verification stays on this session, and the "done"
 * text says so.
 */
void
lattice_verification_session_set_can_publish_internal(
	LatticeVerificationSession *self,
	gboolean                    can_publish
){
	g_return_if_fail(LATTICE_IS_VERIFICATION_SESSION(self));
	self->local_only = !can_publish;
}

/**
 * lattice_verification_session_get_cancel_reason:
 * @self: a #LatticeVerificationSession
 *
 * Returns: (nullable): why a cancelled flow was cancelled, plain text
 */
const gchar *
lattice_verification_session_get_cancel_reason(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	return self->cancel_reason;
}

/**
 * lattice_verification_session_accept:
 * @self: a #LatticeVerificationSession
 * @error: return location for a #GError
 *
 * Accepts an incoming request (the flow becomes READY).
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_verification_session_accept(
	LatticeVerificationSession  *self,
	GError                     **error
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (self->id != NULL)
		return remote_act(self, "accept", NULL, error);
	if (self->request == NULL)
	{
		demo_move(self, LATTICE_VERIFICATION_STATE_READY);
		return TRUE;
	}
	return matrix_verification_request_accept(self->request, error);
}

/**
 * lattice_verification_session_start_sas:
 * @self: a #LatticeVerificationSession
 * @error: return location for a #GError
 *
 * Starts emoji comparison once the flow is READY.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_verification_session_start_sas(
	LatticeVerificationSession  *self,
	GError                     **error
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (self->id != NULL)
		return remote_act(self, "start_sas", NULL, error);
	if (self->request == NULL)
	{
		demo_move(self, LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
		return TRUE;
	}
	return matrix_verification_request_start_sas(self->request, error);
}

/* The seven emoji indices, or FALSE before the keys are exchanged. */
static gboolean
emoji_indices(
	LatticeVerificationSession *self,
	guint8                     *indices
){
	if (self->id != NULL)
	{
		memcpy(indices, self->emoji, sizeof self->emoji);
		return self->has_sas;
	}
	if (self->request == NULL)
	{
		if (self->demo_state != LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED &&
		    self->demo_state != LATTICE_VERIFICATION_STATE_CONFIRMED)
			return FALSE;
		memcpy(indices, self->demo_emoji, 7);
		return TRUE;
	}
	return matrix_verification_request_get_sas_emoji_indices(self->request, indices);
}

/**
 * lattice_verification_session_get_emoji:
 * @self: a #LatticeVerificationSession
 *
 * The seven emoji to compare, once the keys are exchanged.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): seven
 *   emoji, or %NULL
 */
gchar **
lattice_verification_session_get_emoji(
	LatticeVerificationSession *self
){
	guint8 indices[7];
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	if (!emoji_indices(self, indices))
		return NULL;
	out = g_new0(gchar *, 8);
	for (i = 0; i < 7; i++)
		out[i] = g_strdup(matrix_sas_emoji_get_symbol(indices[i]));
	return out;
}

/**
 * lattice_verification_session_get_emoji_names:
 * @self: a #LatticeVerificationSession
 *
 * The English names of the seven emoji (the spec's table), in order.
 *
 * Returns: (transfer full) (array zero-terminated=1) (nullable): seven
 *   names, or %NULL
 */
gchar **
lattice_verification_session_get_emoji_names(
	LatticeVerificationSession *self
){
	guint8 indices[7];
	gchar **out;
	guint i;

	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	if (!emoji_indices(self, indices))
		return NULL;
	out = g_new0(gchar *, 8);
	for (i = 0; i < 7; i++)
		out[i] = g_strdup(matrix_sas_emoji_get_description(indices[i]));
	return out;
}

/**
 * lattice_verification_session_get_decimals:
 * @self: a #LatticeVerificationSession
 * @first: (out): the first number (1000-9191)
 * @second: (out): the second number
 * @third: (out): the third number
 *
 * The three numbers to compare instead of emoji.
 *
 * Returns: %TRUE once the keys are exchanged
 */
gboolean
lattice_verification_session_get_decimals(
	LatticeVerificationSession *self,
	guint                      *first,
	guint                      *second,
	guint                      *third
){
	guint16 a;
	guint16 b;
	guint16 c;

	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	*first = *second = *third = 0;
	if (self->id != NULL)
	{
		*first = self->decimals[0];
		*second = self->decimals[1];
		*third = self->decimals[2];
		return self->has_sas;
	}
	if (self->request == NULL)
	{
		if (self->demo_state != LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED)
			return FALSE;
		*first = 4217;
		*second = 1386;
		*third = 7742;
		return TRUE;
	}
	if (!matrix_verification_request_get_sas_decimals(self->request, &a, &b, &c))
		return FALSE;
	*first = a;
	*second = b;
	*third = c;
	return TRUE;
}

/**
 * lattice_verification_session_confirm:
 * @self: a #LatticeVerificationSession
 * @error: return location for a #GError
 *
 * The user says the emoji (or numbers) match.
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_verification_session_confirm(
	LatticeVerificationSession  *self,
	GError                     **error
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (self->id != NULL)
		return remote_act(self, "confirm", NULL, error);
	if (self->request == NULL)
	{
		demo_move(self, LATTICE_VERIFICATION_STATE_DONE);
		return TRUE;
	}
	return matrix_verification_request_confirm_sas(self->request, error);
}

/**
 * lattice_verification_session_mismatch:
 * @self: a #LatticeVerificationSession
 *
 * The user says they do not match: the flow is cancelled
 * (`m.mismatched_sas`) and nothing is trusted.
 */
void
lattice_verification_session_mismatch(
	LatticeVerificationSession *self
){
	g_return_if_fail(LATTICE_IS_VERIFICATION_SESSION(self));
	if (self->id != NULL)
	{
		(void)remote_act(self, "mismatch", NULL, NULL);
		return;
	}
	if (self->request == NULL)
	{
		g_free(self->cancel_reason);
		self->cancel_reason = g_strdup("The emoji did not match");
		demo_move(self, LATTICE_VERIFICATION_STATE_CANCELLED);
		return;
	}
	if (self->cancel_reason == NULL)
		self->cancel_reason = g_strdup("The emoji did not match");
	matrix_verification_request_mismatch_sas(self->request);
}

/**
 * lattice_verification_session_cancel:
 * @self: a #LatticeVerificationSession
 *
 * Cancels the flow (`m.user`).  Nothing happens to a finished one.
 */
void
lattice_verification_session_cancel(
	LatticeVerificationSession *self
){
	g_return_if_fail(LATTICE_IS_VERIFICATION_SESSION(self));
	if (lattice_verification_session_is_finished(self))
		return;
	if (self->id != NULL)
	{
		(void)remote_act(self, "cancel", NULL, NULL);
		return;
	}
	if (self->cancel_reason == NULL)
		self->cancel_reason = g_strdup("You cancelled it");
	if (self->request == NULL)
	{
		demo_move(self, LATTICE_VERIFICATION_STATE_CANCELLED);
		return;
	}
	matrix_verification_request_cancel(self->request);
}

/**
 * lattice_verification_session_can_show_qr:
 * @self: a #LatticeVerificationSession
 *
 * Returns: whether a QR code can be shown for the other side to scan
 *   (the other side can scan, and this build can draw QR codes)
 */
gboolean
lattice_verification_session_can_show_qr(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (!lattice_qr_is_supported())
		return FALSE;
	if (self->id != NULL)
		return self->qr != NULL;
	if (self->request == NULL)
		return self->demo_state == LATTICE_VERIFICATION_STATE_READY;
	return matrix_verification_request_can_show_qr_code(self->request);
}

/**
 * lattice_verification_session_can_scan_qr:
 * @self: a #LatticeVerificationSession
 *
 * Returns: whether the other side shows a code this side could scan (a
 *   frontend still needs a decoder to offer scanning)
 */
gboolean
lattice_verification_session_can_scan_qr(
	LatticeVerificationSession *self
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (self->id != NULL)
		return self->can_scan;
	if (self->request == NULL)
		return FALSE;
	return matrix_verification_request_can_scan_qr_code(self->request);
}

/**
 * lattice_verification_session_get_qr_modules:
 * @self: a #LatticeVerificationSession
 * @width: (out): the side of the code, in modules
 * @error: return location for a #GError
 *
 * The QR code for the other side to scan, as lattice_qr_encode() modules
 * (1 = dark).  The payload carries a one-time secret: do not save or log
 * the result.
 *
 * Returns: (transfer full) (nullable): the modules, or %NULL
 */
GBytes *
lattice_verification_session_get_qr_modules(
	LatticeVerificationSession  *self,
	guint                       *width,
	GError                     **error
){
	g_autoptr(MatrixQrCode) code = NULL;
	g_autoptr(GBytes) payload = NULL;

	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), NULL);
	g_return_val_if_fail(width != NULL, NULL);
	*width = 0;
	if (self->id != NULL)
	{
		if (self->qr != NULL)
			return lattice_qr_encode(self->qr, width, error);
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND, "there is no code to show now");
		return NULL;
	}
	if (self->request == NULL)
	{
		/* a stand-in payload for the offline demo: no secret in it */
		payload = g_bytes_new_static("MATRIX demo verification code", 29);
		return lattice_qr_encode(payload, width, error);
	}
	code = matrix_verification_request_get_qr_code(self->request, error);
	if (code == NULL)
		return NULL;
	payload = matrix_qr_code_encode(code);
	return lattice_qr_encode(payload, width, error);
}

/**
 * lattice_verification_session_scan_qr:
 * @self: a #LatticeVerificationSession
 * @payload: the bytes a QR decoder read from the other side's code
 * @error: return location for a #GError
 *
 * Hands a scanned code to matrix-glib, which checks every key in it; a
 * code that does not match cancels the flow.
 *
 * Returns: %TRUE if the code matched
 */
gboolean
lattice_verification_session_scan_qr(
	LatticeVerificationSession  *self,
	GBytes                      *payload,
	GError                     **error
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	g_return_val_if_fail(payload != NULL, FALSE);
	if (self->id != NULL)
		return remote_act(self, "scan_qr", payload, error);
	if (self->request == NULL)
	{
		g_set_error_literal(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED, "the demo cannot scan codes");
		return FALSE;
	}
	return matrix_verification_request_scan_qr_code(self->request, payload, error);
}

/**
 * lattice_verification_session_confirm_reciprocation:
 * @self: a #LatticeVerificationSession
 * @error: return location for a #GError
 *
 * The user says the other session reported a successful scan (state
 * %LATTICE_VERIFICATION_STATE_RECIPROCATED).
 *
 * Returns: %TRUE on success
 */
gboolean
lattice_verification_session_confirm_reciprocation(
	LatticeVerificationSession  *self,
	GError                     **error
){
	g_return_val_if_fail(LATTICE_IS_VERIFICATION_SESSION(self), FALSE);
	if (self->id != NULL)
		return remote_act(self, "confirm_reciprocation", NULL, error);
	if (self->request == NULL)
	{
		demo_move(self, LATTICE_VERIFICATION_STATE_DONE);
		return TRUE;
	}
	return matrix_verification_request_confirm_reciprocation(self->request, error);
}
