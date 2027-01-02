/* test-e2ee.c - end-to-end encryption between lattice accounts, against a multi-device mock
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Every test signs real LatticeAccounts in to the in-process homeserver of
 * lattice-test-e2ee.h (127.0.0.1 only) and drives them through the public
 * API: the crypto machine's lifecycle, the key-sharing policy from the
 * config, encrypted send and receive with badges, re-rendering when a key
 * arrives late, the unverified-session gate, SAS verification between two
 * accounts, identity resets, recovery on a second session, encrypted
 * media, the device list, QR bitmaps and SSO identity providers.
 */

#include "lattice-test-e2ee.h"

#include <glib/gstdio.h>
#include <string.h>

/* ── a secret prompt that answers with a fixed password ──────────────── */

#define TEST_TYPE_PROMPT (test_prompt_get_type())
G_DECLARE_FINAL_TYPE(TestPrompt, test_prompt, TEST, PROMPT, GObject)

struct _TestPrompt
{
	GObject  parent_instance;
	gchar   *answer;   /* NULL: the user cancels */
	guint    asked;
};

static void test_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestPrompt, test_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, test_prompt_iface_init))

static void
test_prompt_finalize(
	GObject *object
){
	g_free(TEST_PROMPT(object)->answer);
	G_OBJECT_CLASS(test_prompt_parent_class)->finalize(object);
}

static void
test_prompt_class_init(
	TestPromptClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_prompt_finalize;
}

static void
test_prompt_init(
	TestPrompt *self
){
}

static void
test_prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	TestPrompt *self = TEST_PROMPT(prompt);
	GTask *task;

	self->asked++;
	g_assert_nonnull(title);
	task = g_task_new(self, cancellable, callback, user_data);
	if (self->answer != NULL)
		g_task_return_pointer(task, g_strdup(self->answer), g_free);
	else
		g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "cancelled");
	g_object_unref(task);
}

static gchar *
test_prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
test_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = test_prompt_ask_async;
	iface->ask_passphrase_finish = test_prompt_ask_finish;
}

/* ── a secret store that takes its time, as one on disk does ─────────── */

#define TEST_SLOW_LOOKUP_MS (60)
#define TEST_TYPE_SLOW_SECRETS (test_slow_secrets_get_type())
G_DECLARE_FINAL_TYPE(TestSlowSecrets, test_slow_secrets, TEST, SLOW_SECRETS, GObject)

struct _TestSlowSecrets
{
	GObject            parent_instance;
	MatrixSecretStore *inner;
};

static void test_slow_secrets_iface_init(MatrixSecretStoreInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(TestSlowSecrets, test_slow_secrets, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(MATRIX_TYPE_SECRET_STORE, test_slow_secrets_iface_init))

static void
test_slow_secrets_finalize(
	GObject *object
){
	g_clear_object(&TEST_SLOW_SECRETS(object)->inner);
	G_OBJECT_CLASS(test_slow_secrets_parent_class)->finalize(object);
}

static void
test_slow_secrets_class_init(
	TestSlowSecretsClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = test_slow_secrets_finalize;
}

static void
test_slow_secrets_init(
	TestSlowSecrets *self
){
}

static void
slow_lookup_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GTask) task = G_TASK(user_data);
	GError *error = NULL;
	GBytes *value = matrix_secret_store_lookup_finish(MATRIX_SECRET_STORE(source), result, &error);

	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, value, (GDestroyNotify)g_bytes_unref);
}

static gboolean
slow_lookup_go(
	gpointer user_data
){
	GTask *task = user_data;
	const gchar *const *names = g_task_get_task_data(task);

	matrix_secret_store_lookup_async(TEST_SLOW_SECRETS(g_task_get_source_object(task))->inner, names[0], names[1],
	                                 g_task_get_cancellable(task), slow_lookup_done, task);
	return G_SOURCE_REMOVE;
}

/* The caller goes on with the source object it is given: this store. */
static void
slow_lookup_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	const gchar *names[] = { account, name, NULL };
	GTask *task = g_task_new(store, cancellable, callback, user_data);

	g_task_set_task_data(task, g_strdupv((gchar **)names), (GDestroyNotify)g_strfreev);
	g_timeout_add(TEST_SLOW_LOOKUP_MS, slow_lookup_go, task);
}

static GBytes *
slow_lookup_finish(
	MatrixSecretStore  *store,
	GAsyncResult       *result,
	GError            **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
slow_store_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GBytes              *value,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	matrix_secret_store_store_async(TEST_SLOW_SECRETS(store)->inner, account, name, value, cancellable, callback,
	                                user_data);
}

static gboolean
slow_store_finish(
	MatrixSecretStore  *store,
	GAsyncResult       *result,
	GError            **error
){
	return matrix_secret_store_store_finish(TEST_SLOW_SECRETS(store)->inner, result, error);
}

static void
slow_clear_async(
	MatrixSecretStore   *store,
	const gchar         *account,
	const gchar         *name,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	matrix_secret_store_clear_async(TEST_SLOW_SECRETS(store)->inner, account, name, cancellable, callback, user_data);
}

static gboolean
slow_clear_finish(
	MatrixSecretStore  *store,
	GAsyncResult       *result,
	GError            **error
){
	return matrix_secret_store_clear_finish(TEST_SLOW_SECRETS(store)->inner, result, error);
}

static void
test_slow_secrets_iface_init(
	MatrixSecretStoreInterface *iface
){
	iface->lookup_async = slow_lookup_async;
	iface->lookup_finish = slow_lookup_finish;
	iface->store_async = slow_store_async;
	iface->store_finish = slow_store_finish;
	iface->clear_async = slow_clear_async;
	iface->clear_finish = slow_clear_finish;
}

/* ── parties: one manager (process) and one account each ─────────────── */

typedef struct
{
	LatticeAccountManager *manager;
	ThServer              *th;
	LatticeAccount        *account;
	LatticeSecurityCenter *security;
	TestPrompt            *prompt;
	GObject               *secrets;
	gchar                 *dir;
} Party;

static LatticeConfig *
e2_config_new(
	const gchar *share
){
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;

	config = th_config_new();
	if (share != NULL)
	{
		g_assert_true(lattice_config_set_string(config, "security.share_keys_with", share, &error));
		g_assert_no_error(error);
	}
	return config;
}

/* Waits until the account's crypto is READY and @room_id is known. */
static void
party_wait_ready(
	Party       *p,
	const gchar *room_id
){
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(p->security) == LATTICE_CRYPTO_STATE_READY);
	if (room_id != NULL)
		TH_WAIT_UNTIL(lattice_account_get_room(p->account, room_id) != NULL);
}

static Party *
party_login(
	E2Server      *server,
	LatticeConfig *config,
	const gchar   *user,
	const gchar   *password,
	GObject       *secrets
){
	Party *p;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;

	p = g_new0(Party, 1);
	p->manager = lattice_account_manager_new(config);
	p->dir = th_fresh_dir();
	lattice_account_manager_set_data_dir(p->manager, p->dir);
	p->secrets = (secrets != NULL) ? g_object_ref(secrets) : G_OBJECT(matrix_secret_store_memory_new());
	g_assert_true(lattice_account_manager_set_secret_store(p->manager, p->secrets, &error));
	p->prompt = g_object_new(TEST_TYPE_PROMPT, NULL);
	p->prompt->answer = g_strdup(password);
	lattice_account_manager_set_secret_prompt(p->manager, LATTICE_SECRET_PROMPT(p->prompt));
	p->th = server->th;
	th_use_daemon(p->th, p->manager);
	p->account = lattice_account_manager_new_account(p->manager, th_url(server->th), &error);
	g_assert_no_error(error);
	result = NULL;
	lattice_account_login_password_async(p->account, user, password, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_login_finish(p->account, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	p->security = lattice_account_get_security(p->account);
	return p;
}

static void
party_free(
	Party *p
){
	if (p->manager != NULL)
		lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	g_clear_object(&p->manager);
	g_clear_object(&p->prompt);
	g_clear_object(&p->secrets);
	g_free(p->dir);
	g_free(p);
}

static LatticeChatController *
party_controller(
	Party       *p,
	const gchar *room_id
){
	LatticeChatController *controller;

	controller = lattice_chat_controller_new(room_id, lattice_account_get_timeline(p->account, room_id), NULL, NULL);
	lattice_account_attach_controller(p->account, controller);
	th_catch_up();
	return controller;
}

/* The row whose body is @body, or NULL. */
static LatticeTimelineItem *
find_body(
	Party       *p,
	const gchar *room_id,
	const gchar *body
){
	GListModel *model;
	guint i;

	model = G_LIST_MODEL(lattice_account_get_timeline(p->account, room_id));
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_timeline_item_get_body(item), body) == 0)
			return item;
	}
	return NULL;
}

static guint
count_kind(
	Party                   *p,
	const gchar             *room_id,
	LatticeTimelineItemKind  kind
){
	GListModel *model;
	guint i;
	guint n;

	model = G_LIST_MODEL(lattice_account_get_timeline(p->account, room_id));
	n = 0;
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i);

		if (lattice_timeline_item_get_kind(item) == kind)
			n++;
	}
	return n;
}

/* Whom the identity-reset row in @room_id is about, as its buttons ask. */
static const gchar *
warned_user(
	Party       *p,
	const gchar *room_id
){
	GListModel *model = G_LIST_MODEL(lattice_account_get_timeline(p->account, room_id));
	guint i;

	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i);

		/* the item outlives this frame: the model holds it */
		if (lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING)
			return lattice_timeline_item_get_sender_id(item);
	}
	return NULL;
}

static LatticeRoomFlags
room_flags(
	Party       *p,
	const gchar *room_id
){
	LatticeRoomListItem *item = lattice_room_list_model_lookup(lattice_account_get_rooms(p->account), room_id);

	return (item != NULL) ? lattice_room_list_item_get_flags(item) : LATTICE_ROOM_FLAGS_NONE;
}

/* How many key uploads carried device keys (a new identity). */
static guint
device_key_uploads(
	E2Server *server
){
	guint i;
	guint n;

	n = 0;
	for (i = 0; i < server->th->mock->requests->len; i++)
	{
		const MockRequest *request = g_ptr_array_index(server->th->mock->requests, i);

		if (g_strcmp0(request->path, "/_matrix/client/v3/keys/upload") == 0 &&
		    strstr(request->body, "\"device_keys\"") != NULL)
			n++;
	}
	return n;
}

static void
op_done(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* Runs a lattice_security_center_*_async() and returns its finish. */
#define RUN_OP(center, call, ok, err) \
	G_STMT_START { \
		GAsyncResult *r_ = NULL; \
		call; \
		mock_await(&r_); \
		ok = lattice_security_center_finish(center, r_, err); \
		g_object_unref(r_); \
	} G_STMT_END

static const gchar *const both[] = { TH_ALICE, TH_BOB, NULL };

/* ── lifecycle ───────────────────────────────────────────────────────── */

static void
test_lifecycle(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GObject) secrets = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *fingerprint = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *summary = NULL;
	LatticeAccountManager *again;
	LatticeAccount *account;
	LatticeSecurityCenter *security;
	GAsyncResult *result;
	Party *alice;
	guint uploads;

	server = e2_server_new();
	config = e2_config_new(NULL);
	secrets = G_OBJECT(matrix_secret_store_memory_new());
	alice = party_login(server, config, "alice", "correct horse", secrets);
	g_assert_cmpint(lattice_security_center_get_crypto_state(alice->security), !=, LATTICE_CRYPTO_STATE_UNAVAILABLE);
	party_wait_ready(alice, NULL);
	g_assert_cmpstr(lattice_security_center_get_device_id(alice->security), ==, "ALICE1");
	g_assert_nonnull(lattice_security_center_get_fingerprint(alice->security));
	fingerprint = g_strdup(lattice_security_center_get_fingerprint(alice->security));
	uploads = device_key_uploads(server);
	g_assert_cmpuint(uploads, ==, 1);
	/* no cross-signing yet: recovery should be set up */
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	summary = lattice_security_center_dup_summary(alice->security);
	g_assert_nonnull(strstr(summary, "recovery"));
	g_assert_false(lattice_security_center_needs_verification(alice->security));

	/* a restart restores the same identity: no new device keys */
	dir = g_strdup(alice->dir);
	lattice_account_manager_stop_all(alice->manager);
	g_clear_object(&alice->account);
	g_clear_object(&alice->manager);
	again = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(again, dir);
	g_assert_true(lattice_account_manager_set_secret_store(again, secrets, &error));
	result = NULL;
	lattice_account_manager_load_async(again, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(again, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	account = lattice_account_manager_get_active(again);
	g_assert_nonnull(account);
	security = lattice_account_get_security(account);
	TH_WAIT_UNTIL(lattice_security_center_get_crypto_state(security) == LATTICE_CRYPTO_STATE_READY);
	g_assert_cmpstr(lattice_security_center_get_fingerprint(security), ==, fingerprint);
	g_assert_cmpstr(lattice_security_center_get_device_id(security), ==, "ALICE1");
	th_spin(100);
	g_assert_cmpuint(device_key_uploads(server), ==, uploads);

	/* signing out leaves the center unavailable */
	lattice_account_manager_stop_all(again);
	g_object_unref(again);
	party_free(alice);
	e2_server_free(server);
}

/*
 * The user comes to the window while the encryption still starts (always so
 * at a start by hand): sync waits for it all the same.  Before that, the
 * stored messages were loaded with nothing there to decrypt them, and
 * stayed "Unable to decrypt" until the next start.
 */
static void
test_back_while_starting(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(TestSlowSecrets) slow = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	Party *alice;
	guint back = 0;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "before the restart", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "before the restart") != NULL &&
	              lattice_timeline_item_get_event_id(find_body(alice, E2_ROOM, "before the restart")) != NULL);
	th_spin(100);
	g_clear_object(&controller);

	/* closed, and started again */
	lattice_account_manager_stop_all(alice->manager);
	g_clear_object(&alice->account);
	g_clear_object(&alice->manager);
	/* the daemon, when there is one, holds the store: this start is its */
	if (alice->th->daemons != NULL)
		g_ptr_array_set_size(alice->th->daemons, 0);
	lattice_io_flush();
	slow = g_object_new(TEST_TYPE_SLOW_SECRETS, NULL);
	slow->inner = g_object_ref(MATRIX_SECRET_STORE(alice->secrets));
	alice->manager = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(alice->manager, alice->dir);
	g_assert_true(lattice_account_manager_set_secret_store(alice->manager, G_OBJECT(slow), &error));
	lattice_account_manager_load_async(alice->manager, NULL, mock_store_result, &result);
	{
		gint64 until = g_get_monotonic_time() + TH_WAIT_US;

		/* the window gets the focus while the encryption starts */
		while (g_get_monotonic_time() < until)
		{
			LatticeAccount *account = lattice_account_manager_get_active(alice->manager);
			LatticeCryptoState state = LATTICE_CRYPTO_STATE_UNAVAILABLE;

			if (account != NULL)
				state = lattice_security_center_get_crypto_state(lattice_account_get_security(account));
			if (state == LATTICE_CRYPTO_STATE_READY)
				break;
			if (state == LATTICE_CRYPTO_STATE_STARTING)
			{
				lattice_account_set_user_active(account, FALSE);
				lattice_account_set_user_active(account, TRUE);
				back++;
			}
			if (!g_main_context_iteration(NULL, FALSE))
				g_usleep(200);
		}
	}
	g_assert_cmpuint(back, >, 0);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(alice->manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	alice->account = g_object_ref(lattice_account_manager_get_active(alice->manager));
	alice->security = lattice_account_get_security(alice->account);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_account_get_sync_state(alice->account) == LATTICE_SYNC_STATE_ONLINE);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "before the restart") != NULL);

	party_free(alice);
	e2_server_free(server);
}

/* ── sending, receiving, policy and the gate ─────────────────────────── */

/* Signs @p's account in again from its data directory, as a restart does. */
static void
party_restart(
	Party         *p,
	LatticeConfig *config
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	g_clear_object(&p->manager);
	/* as at the end of the program: what was being written is written */
	lattice_io_flush();
	p->manager = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(p->manager, p->dir);
	g_assert_true(lattice_account_manager_set_secret_store(p->manager, p->secrets, &error));
	lattice_account_manager_set_secret_prompt(p->manager, LATTICE_SECRET_PROMPT(p->prompt));
	th_use_daemon(p->th, p->manager);
	lattice_account_manager_load_async(p->manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(p->manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	p->account = g_object_ref(lattice_account_manager_get_active(p->manager));
	p->security = lattice_account_get_security(p->account);
}

/* The same with the daemon, when there is one, ended too: nothing that was
 * only in memory is left. */
static void
party_quit(
	Party         *p,
	LatticeConfig *config
){
	lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	if (p->th->daemons != NULL)
		g_ptr_array_set_size(p->th->daemons, 0);
	lattice_io_flush();
	party_restart(p, config);
}

/* whether @text went out; %FALSE when the user would be asked first */
static gboolean
sends_without_asking(
	LatticeChatController *controller,
	const gchar           *text
){
	g_autoptr(GError) error = NULL;

	if (lattice_chat_controller_send_text(controller, text, NULL, &error))
		return TRUE;
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	return FALSE;
}

/*
 * "Send anyway" is remembered for the account: after a restart the same
 * sessions do not ask again.  (A session is remembered by user, device
 * and ed25519 key, so any other session still asks.)
 */
static void
test_send_anyway_remembered(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeChatController) after = NULL;
	g_autoptr(GError) error = NULL;
	Party *alice;
	Party *bob;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);

	/* asked once, accepted */
	controller = party_controller(alice, E2_ROOM);
	g_assert_false(lattice_chat_controller_send_text(controller, "first", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(controller);
	g_assert_true(lattice_chat_controller_send_text(controller, "first", NULL, &error));
	g_assert_no_error(error);
	g_clear_object(&controller);

	/* a restart: the same sessions send without asking */
	party_restart(alice, config);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	after = party_controller(alice, E2_ROOM);
	/* what was accepted is read in the background, and until then it asks:
	 * nobody answers here, so it goes out only if that was remembered */
	TH_WAIT_UNTIL(sends_without_asking(after, "after a restart"));
	g_assert_null(lattice_chat_controller_get_unverified(after));

	g_clear_object(&after);
	party_free(bob);
	party_free(alice);
	e2_server_free(server);
}

/* The newest event at the homeserver, as its gateway hands it to @public_key's
 * device, and what that device's helper makes of it. */
static JsonObject *
preview_of_last(
	E2Server    *server,
	const gchar *public_key,
	const gchar *keys
){
	JsonArray *events = e2_array(e2_child(server->rooms, E2_ROOM), "events");
	JsonObject *event = json_array_get_object_element(events, json_array_get_length(events) - 1);
	g_autoptr(JsonNode) node = json_node_init_object(json_node_alloc(), event);
	g_autofree gchar *json = json_to_string(node, FALSE);
	g_autoptr(GBytes) plain = g_bytes_new(json, strlen(json));
	g_autofree gchar *ciphertext = NULL;
	g_autofree gchar *mac = NULL;
	g_autofree gchar *ephemeral = NULL;
	g_autofree gchar *message = NULL;
	g_autofree gchar *answer = NULL;
	g_autoptr(JsonNode) parsed = NULL;

	g_assert_cmpstr(json_object_get_string_member(event, "type"), ==, "m.room.encrypted");
	g_assert_true(matrix_crypto_provider_pk_encrypt(matrix_crypto_provider_get_default(), public_key, plain,
	                                                &ciphertext, &mac, &ephemeral, NULL));
	message = g_strdup_printf("{\"room_id\":\"" E2_ROOM "\",\"org.lattice.sealed\":"
	                          "{\"ciphertext\":\"%s\",\"mac\":\"%s\",\"ephemeral\":\"%s\"}}",
	                          ciphertext, mac, ephemeral);
	answer = lattice_preview_open(message, keys);
	g_assert_nonnull(answer);
	parsed = json_from_string(answer, NULL);
	return json_node_dup_object(parsed);
}

/* A notification's helper reads what comes after the export, and no more. */
static void
test_previews(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GListStore) accounts = g_list_store_new(LATTICE_TYPE_ACCOUNT);
	g_autoptr(GError) error = NULL;
	g_autoptr(JsonObject) before = NULL;
	g_autoptr(JsonObject) after = NULL;
	g_autofree gchar *public_key = NULL;
	g_autofree gchar *key = lattice_preview_key_new(&public_key, NULL);
	g_autofree gchar *keys = NULL;
	GAsyncResult *result = NULL;
	Party *alice;
	Party *bob;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	g_assert_true(lattice_config_set_string(config, "security.share_keys_with", "all", NULL));
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_UNVERIFIED);
	controller = party_controller(alice, E2_ROOM);
	g_assert_false(lattice_chat_controller_send_text(controller, "before", NULL, NULL));
	lattice_chat_controller_accept_unverified(controller);
	g_assert_true(lattice_chat_controller_send_text(controller, "before", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(find_body(bob, E2_ROOM, "before") != NULL);

	g_list_store_append(accounts, bob->account);
	lattice_previews_export_async(G_LIST_MODEL(accounts), key, NULL, mock_store_result, &result);
	TH_WAIT_UNTIL(result != NULL);
	keys = lattice_previews_export_finish(result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_nonnull(strstr(keys, E2_ROOM "|"));
	before = preview_of_last(server, public_key, keys);
	g_assert_cmpstr(json_object_get_string_member(before, "title"), ==, TH_ALICE);
	g_assert_false(json_object_has_member(before, "body"));

	g_assert_true(lattice_chat_controller_send_text(controller, "after", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(find_body(bob, E2_ROOM, "after") != NULL);
	after = preview_of_last(server, public_key, keys);
	g_assert_cmpstr(json_object_get_string_member(after, "body"), ==, "after");

	g_clear_object(&controller);
	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

static void
test_send_receive_policy(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;
	Party *alice;
	Party *bob;
	guint puts;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	g_assert_true(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_ENCRYPTED);

	/* alice learns bob's session; the room is not all verified */
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_UNVERIFIED);
	g_assert_cmpint(lattice_room_flags_get_trust(room_flags(alice, E2_ROOM)), ==, LATTICE_TRUST_LEVEL_UNVERIFIED);
	g_assert_cmpint(lattice_security_center_get_user_trust(alice->security, TH_BOB), ==,
	                LATTICE_TRUST_LEVEL_UNVERIFIED);

	/* the gate: an unverified session asks first (security.warn_unverified_devices) */
	controller = party_controller(alice, E2_ROOM);
	g_assert_false(lattice_chat_controller_send_text(controller, "withheld", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_nonnull(strstr(error->message, "not verified"));
	g_assert_nonnull(lattice_chat_controller_get_unverified(controller));
	g_clear_error(&error);
	puts = th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/" E2_ROOM "/send/");
	g_assert_cmpuint(puts, ==, 0);
	lattice_chat_controller_accept_unverified(controller);
	g_assert_null(lattice_chat_controller_get_unverified(controller));

	/* share_keys_with: verified (the default): bob's unverified session gets no key */
	g_assert_true(lattice_chat_controller_send_text(controller, "withheld", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "Unable to decrypt this message")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNDECRYPTABLE);
	g_assert_nonnull(lattice_timeline_item_get_verification_detail(item));
	g_assert_null(find_body(bob, E2_ROOM, "withheld"));
	/* nothing in clear on the wire */
	{
		const MockRequest *put = th_last_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/" E2_ROOM "/send/");

		g_assert_true(put != NULL && strstr(put->body, "withheld") == NULL);
	}

	/* the policy follows the config at once: share with everyone */
	g_assert_true(lattice_config_set_string(config, "security.share_keys_with", "all", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_chat_controller_send_text(controller, "hello bob", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "hello bob")) != NULL);
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNVERIFIED);
	g_assert_cmpstr(lattice_verification_describe(LATTICE_VERIFICATION_UNVERIFIED), !=, "");
	/* alice's own copy */
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "hello bob")) != NULL &&
	              lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT);

	/* editing the own encrypted message once its remote copy replaced the
	 * echo (matrix_room_send_edit() checks the decrypted original since
	 * matrix-glib v0.6.2; lattice used to work around it) */
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "hello bob")) != NULL &&
	              lattice_timeline_item_get_event_id(item) != NULL &&
	              g_str_has_prefix(lattice_timeline_item_get_event_id(item), "$"));
	{
		g_autofree gchar *target = g_strdup(lattice_timeline_item_get_event_id(item));

		g_assert_true(lattice_chat_controller_edit(controller, target, "hello bob, edited", &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "hello bob, edited")) != NULL);
		g_assert_true(lattice_timeline_item_get_edited(item));
		g_assert_true(lattice_timeline_item_get_encrypted(item));
	}

	/* the warning off: no gate */
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	{
		g_autoptr(LatticeChatController) fresh = party_controller(alice, E2_ROOM);

		g_assert_true(lattice_chat_controller_send_text(fresh, "no gate", NULL, &error));
		g_assert_no_error(error);
	}
	TH_WAIT_UNTIL(find_body(bob, E2_ROOM, "no gate") != NULL);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/*
 * Exporting a live encrypted room: the gate, then JSON with each event as
 * received (m.room.encrypted ciphertext) and the decrypted event beside
 * it, and an org file with the plaintext under its warning.
 */
static void
test_export_live(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeExportOptions) options = NULL;
	g_autoptr(JsonParser) parser = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *org = NULL;
	g_autofree gchar *text = NULL;
	GAsyncResult *result = NULL;
	LatticeRoom *room;
	JsonArray *events;
	Party *alice;
	Party *bob;
	guint n = 0;
	guint i;
	gboolean found = FALSE;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) == 1);
	controller = party_controller(bob, E2_ROOM);
	lattice_chat_controller_accept_unverified(controller);
	if (!lattice_chat_controller_send_text(controller, "export me", NULL, &error))
	{
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_clear_error(&error);
		lattice_chat_controller_accept_unverified(controller);
		g_assert_true(lattice_chat_controller_send_text(controller, "export me", NULL, &error));
	}
	g_assert_no_error(error);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "export me") != NULL);

	room = lattice_account_get_room(alice->account, E2_ROOM);
	g_assert_nonnull(room);
	dir = g_dir_make_tmp("lattice-export-XXXXXX", &error);
	g_assert_no_error(error);
	path = g_build_filename(dir, "room.json", NULL);

	/* the plaintext gate */
	lattice_room_export_async(room, LATTICE_EXPORT_FORMAT_JSON, path, NULL, NULL, op_done, &result);
	mock_await(&result);
	g_assert_false(lattice_room_export_finish(room, result, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_clear_object(&result);
	g_assert_false(g_file_test(path, G_FILE_TEST_EXISTS));

	options = lattice_export_options_new();
	lattice_export_options_set_confirmed(options, TRUE);
	lattice_room_export_async(room, LATTICE_EXPORT_FORMAT_JSON, path, options, NULL, op_done, &result);
	mock_await(&result);
	g_assert_true(lattice_room_export_finish(room, result, &n, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_cmpuint(n, >, 0);

	parser = json_parser_new();
	g_assert_true(json_parser_load_from_file(parser, path, &error));
	g_assert_no_error(error);
	events = json_object_get_array_member(json_node_get_object(json_parser_get_root(parser)), "events");
	for (i = 0; i < json_array_get_length(events); i++)
	{
		JsonObject *ev = json_array_get_object_element(events, i);
		JsonObject *dec;

		if (g_strcmp0(json_object_get_string_member_with_default(ev, "type", ""), "m.room.encrypted") != 0 ||
		    !json_object_has_member(ev, "decrypted"))
			continue;
		dec = json_object_get_object_member(ev, "decrypted");
		if (g_strcmp0(json_object_get_string_member_with_default(json_object_get_object_member(dec, "content"),
		                                                          "body", ""), "export me") == 0)
		{
			/* as received: ciphertext, no plaintext beside the decrypted copy */
			g_assert_true(json_object_has_member(json_object_get_object_member(ev, "content"), "ciphertext"));
			g_assert_false(json_object_has_member(ev, "lattice_synthesized"));
			found = TRUE;
		}
	}
	g_assert_true(found);

	/* org: the plaintext, under the warning */
	org = g_build_filename(dir, "room.org", NULL);
	lattice_room_export_async(room, LATTICE_EXPORT_FORMAT_ORG, org, options, NULL, op_done, &result);
	mock_await(&result);
	g_assert_true(lattice_room_export_finish(room, result, NULL, &error));
	g_assert_no_error(error);
	g_clear_object(&result);
	g_assert_true(g_file_get_contents(org, &text, NULL, NULL));
	g_assert_nonnull(strstr(text, "# WARNING: "));
	g_assert_nonnull(strstr(text, "\nexport me\n"));

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* A key that arrives after its message: the row re-renders in place. */
static void
test_late_key_rerender(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *event_id = NULL;
	LatticeTimelineItem *item;
	Party *alice;
	Party *bob;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);

	server->hold_to_device = TRUE;
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "late key", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "Unable to decrypt this message")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE);
	event_id = g_strdup(lattice_timeline_item_get_event_id(item));

	e2_release_to_device(server);
	TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "late key")) != NULL);
	/* the same row (same event), now text */
	g_assert_cmpstr(lattice_timeline_item_get_event_id(item), ==, event_id);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_assert_cmpuint(count_kind(bob, E2_ROOM, LATTICE_TIMELINE_ITEM_KIND_ENCRYPTED_UNDECRYPTABLE), ==, 0);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── SAS verification between two accounts ───────────────────────────── */

static void
on_requested(
	LatticeSecurityCenter      *center,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	g_set_object((LatticeVerificationSession **)user_data, session);
}

static void
test_sas(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) emoji_a = NULL;
	g_auto(GStrv) emoji_b = NULL;
	g_auto(GStrv) names = NULL;
	g_autofree gchar *status = NULL;
	LatticeTimelineItem *item;
	guint a1;
	guint a2;
	guint a3;
	guint b1;
	guint b2;
	guint b3;
	Party *alice;
	Party *bob;
	GListModel *devices;
	g_autoptr(LatticeDevice) device = NULL;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) == 1);
	g_signal_connect(bob->security, "verification-requested", G_CALLBACK(on_requested), &incoming);

	/* bob writes before anyone is verified: alice shows "unverified
	 * session" on it, until the verification below */
	{
		g_autoptr(LatticeChatController) early = party_controller(bob, E2_ROOM);

		if (!lattice_chat_controller_send_text(early, "before the verification", NULL, &error))
		{
			g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
			g_clear_error(&error);
			lattice_chat_controller_accept_unverified(early);
			g_assert_true(lattice_chat_controller_send_text(early, "before the verification", NULL, &error));
		}
		g_assert_no_error(error);
		TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "before the verification")) != NULL);
		g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNVERIFIED);
	}

	/* alice asks bob's session */
	outgoing = lattice_security_center_verify_device(alice->security, TH_BOB, "BOB2", &error);
	g_assert_no_error(error);
	g_assert_nonnull(outgoing);
	g_assert_false(lattice_verification_session_get_incoming(outgoing));
	g_assert_true(g_str_has_prefix(lattice_verification_session_get_title(outgoing), "Verify "));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_security_center_get_sessions(alice->security)), ==, 1);
	TH_WAIT_UNTIL(incoming != NULL);
	g_assert_true(lattice_verification_session_get_incoming(incoming));
	status = lattice_verification_session_dup_status_text(incoming);
	g_assert_nonnull(strstr(status, "wants to verify"));
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY);
	g_assert_null(lattice_verification_session_get_emoji(outgoing));
	g_assert_true(lattice_verification_session_start_sas(outgoing, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);

	/* both sides see the same seven emoji, with names, and the same numbers */
	emoji_a = lattice_verification_session_get_emoji(outgoing);
	emoji_b = lattice_verification_session_get_emoji(incoming);
	names = lattice_verification_session_get_emoji_names(outgoing);
	g_assert_cmpuint(g_strv_length(emoji_a), ==, 7);
	g_assert_cmpuint(g_strv_length(names), ==, 7);
	g_assert_true(g_strv_equal((const gchar * const *)emoji_a, (const gchar * const *)emoji_b));
	g_assert_true(lattice_verification_session_get_decimals(outgoing, &a1, &a2, &a3));
	g_assert_true(lattice_verification_session_get_decimals(incoming, &b1, &b2, &b3));
	g_assert_cmpuint(a1, ==, b1);
	g_assert_cmpuint(a2, ==, b2);
	g_assert_cmpuint(a3, ==, b3);
	g_assert_cmpuint(a1, >=, 1000);

	/* nothing is verified before both confirm */
	device = g_list_model_get_item(lattice_security_center_get_devices(alice->security, TH_BOB), 0);
	g_assert_false(lattice_device_get_verified(device));
	g_assert_true(lattice_verification_session_confirm(outgoing, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_CONFIRMED);
	g_assert_true(lattice_verification_session_confirm(incoming, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_DONE &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_DONE);
	g_clear_pointer(&status, g_free);
	status = lattice_verification_session_dup_status_text(outgoing);
	g_assert_nonnull(strstr(status, "Verified"));
	/* alice holds no cross-signing keys here: the text says the
	 * verification stays on this session */
	g_assert_nonnull(strstr(status, "Verified on this session"));
	g_assert_nonnull(strstr(status, "cross-signing keys"));
	/* the message from before the verification is verified now too: its
	 * verdict follows trust, it is not kept from when it was decrypted */
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "before the verification")) != NULL &&
	              lattice_timeline_item_get_verification(item) == LATTICE_VERIFICATION_VERIFIED);
	/* finished sessions leave the list */
	g_assert_cmpuint(g_list_model_get_n_items(lattice_security_center_get_sessions(alice->security)), ==, 0);

	/* bob's session is verified for alice: device, user, room, member shields */
	devices = lattice_security_center_get_devices(alice->security, TH_BOB);
	g_clear_object(&device);
	device = g_list_model_get_item(devices, 0);
	g_assert_true(lattice_device_get_verified(device));
	g_assert_cmpint(lattice_security_center_get_user_trust(alice->security, TH_BOB), ==, LATTICE_TRUST_LEVEL_VERIFIED);
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_VERIFIED);
	{
		GListModel *members = lattice_account_get_members(alice->account, E2_ROOM);
		guint i;
		gboolean seen = FALSE;

		th_catch_up();
		for (i = 0; i < g_list_model_get_n_items(members); i++)
		{
			g_autoptr(LatticeMember) m = g_list_model_get_item(members, i);

			if (g_strcmp0(lattice_member_get_user_id(m), TH_BOB) == 0)
			{
				g_assert_cmpint(lattice_member_get_trust(m), ==, LATTICE_TRUST_LEVEL_VERIFIED);
				seen = TRUE;
			}
		}
		g_assert_true(seen);
	}

	/* bob writes: alice shows the verified badge */
	controller = party_controller(bob, E2_ROOM);
	lattice_chat_controller_accept_unverified(controller);
	if (!lattice_chat_controller_send_text(controller, "verified hello", NULL, &error))
	{
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
		g_clear_error(&error);
		lattice_chat_controller_accept_unverified(controller);
		g_assert_true(lattice_chat_controller_send_text(controller, "verified hello", NULL, &error));
	}
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "verified hello")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* @flow asked for by @from without encryption, and accepted by @party */
static LatticeVerificationSession *
accept_plain_request(
	E2Server     *server,
	Party        *party,
	const gchar  *from,
	const gchar  *from_device,
	const gchar  *flow,
	LatticeVerificationSession **incoming
){
	g_autoptr(GError) error = NULL;
	const gchar *device = lattice_security_center_get_device_id(party->security);

	g_clear_object(incoming);
	e2_send_plain_verification(server, from, from_device, lattice_account_get_user_id(party->account),
	                        device, flow, FALSE);
	TH_WAIT_UNTIL(*incoming != NULL);
	g_assert_true(lattice_verification_session_accept(*incoming, &error));
	g_assert_no_error(error);
	/* at once here, a moment later through the daemon */
	TH_WAIT_UNTIL(lattice_verification_session_get_state(*incoming) == LATTICE_VERIFICATION_STATE_READY);
	return g_object_ref(*incoming);
}

/* Answers without encryption: not taken, and the user is told what to do
 * instead of being left waiting; taken from who is listed, and only while
 * nobody else is verifying. */
static void
test_unencrypted_verification(void)
{
	E2Server *server;
	const gchar *bob_only[] = { TH_BOB, NULL };
	const gchar *other[] = { "@mallory:example.org", NULL };
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	Party *alice;
	Party *bob;
	Party *second;
	/* copies: what the daemon says of an account replaces the strings */
	g_autofree gchar *mine = NULL;
	g_autofree gchar *device = NULL;
	g_autofree gchar *others = NULL;
	guint i;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	second = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	party_wait_ready(second, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, NULL)) == 2);
	mine = g_strdup(lattice_security_center_get_device_id(alice->security));
	device = g_strdup(lattice_security_center_get_device_id(bob->security));
	others = g_strdup(lattice_security_center_get_device_id(second->security));
	g_signal_connect(alice->security, "verification-requested", G_CALLBACK(on_requested), &incoming);

	/* nobody is listed, then somebody else is: dropped, and said */
	for (i = 0; i < 2; i++)
	{
		g_autofree gchar *flow = g_strdup_printf("plain-%u", i);
		g_autofree gchar *status = NULL;
		g_autoptr(LatticeVerificationSession) session = NULL;

		if (i == 1)
			g_assert_true(lattice_config_set_string_list(config, "security.verify_unencrypted_users", other,
			                                             &error));
		session = accept_plain_request(server, alice, TH_BOB, device, flow, &incoming);
		e2_send_plain_verification(server, TH_BOB, device, TH_ALICE, mine,
		                        flow, TRUE);
		TH_WAIT_UNTIL((g_free(status), status = lattice_verification_session_dup_status_text(session),
		               strstr(status, "without encryption") != NULL));
		g_assert_nonnull(strstr(status, "security.verify_unencrypted_users"));
		g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_READY);
		lattice_verification_session_cancel(session);
		TH_WAIT_UNTIL(lattice_verification_session_is_finished(session));
	}

	/* bob is listed */
	g_assert_true(lattice_config_set_string_list(config, "security.verify_unencrypted_users", bob_only, &error));
	g_assert_no_error(error);
	{
		g_autoptr(LatticeVerificationSession) session = NULL;

		session = accept_plain_request(server, alice, TH_BOB, device, "plain-listed", &incoming);
		e2_send_plain_verification(server, TH_BOB, device, TH_ALICE, mine,
		                        "plain-listed", TRUE);
		TH_WAIT_UNTIL(lattice_verification_session_get_state(session) == LATTICE_VERIFICATION_STATE_STARTED);
		lattice_verification_session_cancel(session);
		TH_WAIT_UNTIL(lattice_verification_session_is_finished(session));
	}

	/* alice's own other session, not listed, verifies at the same time:
	 * neither is taken without encryption */
	{
		g_autoptr(LatticeVerificationSession) session = NULL;
		g_autoptr(LatticeVerificationSession) own = NULL;
		g_autofree gchar *status = NULL;

		session = accept_plain_request(server, alice, TH_BOB, device, "plain-two", &incoming);
		own = accept_plain_request(server, alice, TH_ALICE, others,
		                           "plain-own", &incoming);
		e2_send_plain_verification(server, TH_ALICE, others, TH_ALICE,
		                        mine, "plain-own", TRUE);
		TH_WAIT_UNTIL((g_free(status), status = lattice_verification_session_dup_status_text(own),
		               strstr(status, "recovery key") != NULL));
		g_assert_cmpint(lattice_verification_session_get_state(own), ==, LATTICE_VERIFICATION_STATE_READY);
		/* over: bob's is the only one again */
		lattice_verification_session_cancel(own);
		TH_WAIT_UNTIL(lattice_verification_session_is_finished(own));
		e2_send_plain_verification(server, TH_BOB, device, TH_ALICE, mine,
		                        "plain-two", TRUE);
		TH_WAIT_UNTIL(lattice_verification_session_get_state(session) == LATTICE_VERIFICATION_STATE_STARTED);
	}

	/* the switch for everybody: alice's own session, not listed, is taken too */
	g_assert_true(lattice_config_set_boolean(config, "security.verify_unencrypted", TRUE, &error));
	g_assert_no_error(error);
	{
		g_autoptr(LatticeVerificationSession) own = NULL;

		own = accept_plain_request(server, alice, TH_ALICE, others, "plain-everybody", &incoming);
		e2_send_plain_verification(server, TH_ALICE, others, TH_ALICE, mine, "plain-everybody", TRUE);
		TH_WAIT_UNTIL(lattice_verification_session_get_state(own) == LATTICE_VERIFICATION_STATE_STARTED);
		lattice_verification_session_cancel(own);
		TH_WAIT_UNTIL(lattice_verification_session_is_finished(own));
	}

	/* and off again, with somebody else listed: dropped, as at first */
	g_assert_true(lattice_config_set_boolean(config, "security.verify_unencrypted", FALSE, &error));
	g_assert_true(lattice_config_set_string_list(config, "security.verify_unencrypted_users", other, &error));
	g_assert_no_error(error);
	{
		g_autoptr(LatticeVerificationSession) session = NULL;
		g_autofree gchar *status = NULL;

		session = accept_plain_request(server, alice, TH_BOB, device, "plain-off", &incoming);
		e2_send_plain_verification(server, TH_BOB, device, TH_ALICE, mine, "plain-off", TRUE);
		TH_WAIT_UNTIL((g_free(status), status = lattice_verification_session_dup_status_text(session),
		               strstr(status, "without encryption") != NULL));
		g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_READY);
	}

	party_free(second);
	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* A mismatch cancels with a reason and trusts nothing. */
static void
test_sas_mismatch(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *status = NULL;
	g_autoptr(LatticeDevice) device = NULL;
	Party *alice;
	Party *bob;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) == 1);
	g_signal_connect(bob->security, "verification-requested", G_CALLBACK(on_requested), &incoming);
	outgoing = lattice_security_center_verify_device(alice->security, TH_BOB, "BOB2", &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(incoming != NULL);
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY);
	g_assert_true(lattice_verification_session_start_sas(outgoing, &error));
	TH_WAIT_UNTIL(lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
	lattice_verification_session_mismatch(incoming);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_CANCELLED);
	g_assert_true(lattice_verification_session_is_finished(incoming));
	status = lattice_verification_session_dup_status_text(outgoing);
	g_assert_nonnull(strstr(status, "cancelled"));
	g_assert_nonnull(lattice_verification_session_get_cancel_reason(outgoing));
	device = g_list_model_get_item(lattice_security_center_get_devices(alice->security, TH_BOB), 0);
	g_assert_false(lattice_device_get_verified(device));

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── identity reset ──────────────────────────────────────────────────── */

static void
test_identity_reset(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	GAsyncResult *result;
	Party *alice;
	Party *bob;
	gboolean ok;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	(void)lattice_account_get_timeline(alice->account, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(bob->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);

	/* bob sets up recovery: cross-signing behind the password prompt */
	result = NULL;
	lattice_security_center_setup_recovery_async(bob->security, NULL, FALSE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(bob->security, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(key);
	g_object_unref(result);
	g_assert_cmpuint(bob->prompt->asked, ==, 1);
	g_assert_cmpint(lattice_security_center_get_cross_signing(bob->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_true(lattice_security_center_get_has_cross_signing_keys(bob->security));
	g_assert_true(lattice_security_center_get_has_secret_storage(bob->security));
	g_assert_false(lattice_security_center_get_busy(bob->security));
	lattice_secret_free(g_steal_pointer(&key));
	th_spin(300);
	g_assert_cmpuint(count_kind(alice, E2_ROOM, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING), ==, 0);

	/* then resets it: alice gets a warning row and the room shield */
	result = NULL;
	lattice_security_center_setup_recovery_async(bob->security, NULL, TRUE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(bob->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	lattice_secret_free(g_steal_pointer(&key));
	TH_WAIT_UNTIL(count_kind(alice, E2_ROOM, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING) == 1);
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_IDENTITY_CHANGED);
	(void)lattice_security_center_get_user_trust(alice->security, TH_BOB);
	th_catch_up();
	g_assert_cmpint(lattice_room_flags_get_trust(room_flags(alice, E2_ROOM)), ==,
	                LATTICE_TRUST_LEVEL_IDENTITY_CHANGED);
	g_assert_cmpint(lattice_security_center_get_user_trust(alice->security, TH_BOB), ==,
	                LATTICE_TRUST_LEVEL_IDENTITY_CHANGED);

	/* "Verify..." on the row: bob is asked in the room, and answers */
	{
		g_autoptr(LatticeVerificationSession) outgoing = NULL;
		g_autoptr(LatticeVerificationSession) incoming = NULL;

		g_signal_connect(bob->security, "verification-requested", G_CALLBACK(on_requested), &incoming);
		outgoing = lattice_security_center_verify_user(alice->security, E2_ROOM,
		                                               warned_user(alice, E2_ROOM), &error);
		g_assert_no_error(error);
		g_assert_nonnull(outgoing);
		g_assert_cmpint(lattice_verification_session_get_state(outgoing), ==, LATTICE_VERIFICATION_STATE_REQUESTED);
		TH_WAIT_UNTIL(incoming != NULL);
		g_assert_true(lattice_verification_session_accept(incoming, &error));
		g_assert_no_error(error);
		TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY);
		lattice_verification_session_cancel(outgoing);
		TH_WAIT_UNTIL(lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_CANCELLED);
		g_signal_handlers_disconnect_by_data(bob->security, &incoming);
		/* nothing came of it: the row stays */
		g_assert_cmpuint(count_kind(alice, E2_ROOM, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING), ==, 1);
	}

	/* "I understand" clears the shield, and the row goes */
	g_assert_true(lattice_security_center_acknowledge_identity(alice->security, TH_BOB, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(!(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_IDENTITY_CHANGED));
	TH_WAIT_UNTIL(count_kind(alice, E2_ROOM, LATTICE_TIMELINE_ITEM_KIND_SECURITY_WARNING) == 0);

	/* a cancelled password prompt fails cleanly */
	g_clear_pointer(&bob->prompt->answer, g_free);
	result = NULL;
	lattice_security_center_setup_recovery_async(bob->security, NULL, TRUE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(bob->security, result, &error);
	g_assert_null(key);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_object_unref(result);
	(void)ok;

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── recovery on a second session ────────────────────────────────────── */

static void
test_recovery(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	LatticeTimelineItem *item;
	GAsyncResult *result;
	Party *alice;
	Party *alice2;
	gboolean ok;
	guint signatures;
	GListModel *devices;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);

	/* set up recovery with a passphrase: key backup comes with it */
	result = NULL;
	lattice_security_center_setup_recovery_async(alice->security, "a long and memorable passphrase", FALSE, NULL,
	                                             op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(alice->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_nonnull(key);
	g_assert_cmpuint(strlen(key), >, 40);
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(alice->security) == LATTICE_KEY_BACKUP_ENABLED);

	/* a message whose key goes to the backup */
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "remember me", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(server->backup_keys != NULL && json_object_has_member(server->backup_keys, "rooms"));

	/* a new session: not trusted yet, the banner shows */
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	g_assert_cmpstr(lattice_security_center_get_device_id(alice2->security), ==, "ALICE2");
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice2->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	g_assert_true(lattice_security_center_needs_verification(alice2->security));
	/* the identity exists: never offer to set it up (that would replace it) */
	g_assert_false(lattice_security_center_needs_setup(alice2->security));
	TH_WAIT_UNTIL(find_body(alice2, E2_ROOM, "Unable to decrypt this message") != NULL);

	/* a wrong key is refused with a plain message */
	RUN_OP(alice2->security,
	       lattice_security_center_unlock_async(alice2->security, "EsTc 1234 5678 9abc", FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_false(ok);
	g_assert_nonnull(error);
	g_assert_nonnull(lattice_security_center_get_status_text(alice2->security));
	g_clear_error(&error);

	/* the recovery key: cross-signing back, backup restored, history readable */
	signatures = th_count_prefix(server->th, "POST", "/_matrix/client/v3/keys/signatures/upload");
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	/* ... and the unlock signs this session (matrix-glib #273: it did not,
	 * so every other client saw it unverified and withheld room keys):
	 * the first session sees it verified through cross-signing */
	TH_WAIT_UNTIL(th_count_prefix(server->th, "POST", "/_matrix/client/v3/keys/signatures/upload") > signatures);
	{
		gboolean seen = FALSE;
		guint i;

		RUN_OP(alice->security, lattice_security_center_refresh_async(alice->security, NULL, op_done, &r_), ok,
		       &error);
		g_assert_no_error(error);
		devices = lattice_security_center_get_devices(alice->security, NULL);
		th_catch_up();
		for (i = 0; i < g_list_model_get_n_items(devices); i++)
		{
			g_autoptr(LatticeDevice) d = g_list_model_get_item(devices, i);

			if (g_strcmp0(lattice_device_get_device_id(d), "ALICE2") != 0)
				continue;
			g_assert_true(lattice_device_get_verified(d));
			g_assert_false(lattice_device_get_locally_verified(d));
			seen = TRUE;
		}
		g_assert_true(seen);
	}
	lattice_secret_free(g_steal_pointer(&key));
	g_assert_cmpint(lattice_security_center_get_cross_signing(alice2->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_true(lattice_security_center_get_has_cross_signing_keys(alice2->security));
	g_assert_cmpint(lattice_security_center_get_key_backup(alice2->security), ==, LATTICE_KEY_BACKUP_ENABLED);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice2->security), >=, 1);
	g_assert_false(lattice_security_center_needs_verification(alice2->security));
	TH_WAIT_UNTIL((item = find_body(alice2, E2_ROOM, "remember me")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNTRUSTED_FORWARDED);

	/* the passphrase opens it too (on a third session) */
	{
		Party *alice3 = party_login(server, config, "alice", "correct horse", NULL);

		party_wait_ready(alice3, NULL);
		TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice3->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
		RUN_OP(alice3->security,
		       lattice_security_center_unlock_async(alice3->security, "a long and memorable passphrase", TRUE, NULL,
		                                            op_done, &r_), ok, &error);
		g_assert_no_error(error);
		g_assert_true(ok);
		g_assert_cmpint(lattice_security_center_get_cross_signing(alice3->security), ==,
		                LATTICE_CROSS_SIGNING_TRUSTED);
		party_free(alice3);
	}

	party_free(alice);
	party_free(alice2);
	e2_server_free(server);
}

/* Sets recovery up and returns the recovery key (never NULL). */
static gchar *
setup_recovery(
	Party *p
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;
	gchar *key;

	lattice_security_center_setup_recovery_async(p->security, NULL, FALSE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(p->security, result, &error);
	g_assert_no_error(error);
	g_assert_nonnull(key);
	g_object_unref(result);
	return key;
}

/*
 * test_recovery_key_shown:
 *
 * A recovery key that was made opens the account's secret storage: the
 * user gets it also when the key backup after it fails, with a sentence
 * that says so, and when the key of the new backup could not be stored.
 */
static void
test_recovery_key_shown(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	Party *alice;
	Party *alice2;
	gchar *key;
	gboolean ok;

	server = e2_server_new();
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, NULL);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);

	/* 1. no backup */
	server->refuse_backup = TRUE;
	key = setup_recovery(alice);
	TH_WAIT_UNTIL(lattice_security_center_get_recovery_warning(alice->security) != NULL);
	g_assert_nonnull(strstr(lattice_security_center_get_recovery_warning(alice->security), "key backup"));
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));
	g_assert_cmpint(lattice_security_center_get_backup_key_storage(alice->security), !=,
	                LATTICE_BACKUP_KEY_STORAGE_STORED);
	/* the key is the one that opens the account */
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, NULL);
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	party_free(alice2);
	lattice_secret_free(key);

	/* 2. a backup, but its key does not reach the storage */
	server->refuse_backup = FALSE;
	server->refuse_data = "m.megolm_backup.v1";
	key = setup_recovery(alice);
	lattice_secret_free(key);
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(alice->security) == LATTICE_KEY_BACKUP_ENABLED);
	TH_WAIT_UNTIL(lattice_security_center_get_backup_key_storage(alice->security) ==
	              LATTICE_BACKUP_KEY_STORAGE_NOT_STORED);
	g_assert_nonnull(lattice_security_center_get_recovery_warning(alice->security));
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));

	/* 3. again: refused, and said; then stored */
	RUN_OP(alice->security, lattice_security_center_store_backup_key_async(alice->security, NULL, op_done, &r_), ok,
	       &error);
	g_assert_false(ok);
	g_assert_nonnull(error);
	g_clear_error(&error);
	server->refuse_data = NULL;
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));
	RUN_OP(alice->security, lattice_security_center_store_backup_key_async(alice->security, NULL, op_done, &r_), ok,
	       &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	TH_WAIT_UNTIL(lattice_security_center_get_backup_key_storage(alice->security) ==
	              LATTICE_BACKUP_KEY_STORAGE_STORED);
	/* the password prompt was for the new identity only */
	g_assert_cmpuint(alice->prompt->asked, <=, 1);
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));

	/* 4. all of it works: no warning is left */
	key = setup_recovery(alice);
	lattice_secret_free(key);
	TH_WAIT_UNTIL(lattice_security_center_get_recovery_warning(alice->security) == NULL);
	TH_WAIT_UNTIL(lattice_security_center_get_backup_key_storage(alice->security) ==
	              LATTICE_BACKUP_KEY_STORAGE_STORED);
	party_free(alice);
	e2_server_free(server);
}

/*
 * test_backup_after_restart:
 *
 * Recovery was set up in an earlier run, without a key backup.  Turning
 * the backup on asks for the recovery key, because the backup's key goes
 * into the storage it opens; a new session then reads the old message
 * with nothing but the recovery key.  Cancelled, nothing is made.
 */
static void
test_backup_after_restart(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	Party *alice;
	Party *alice2;
	gchar *key;
	gboolean ok;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	g_assert_true(lattice_config_set_boolean(config, "security.key_backup", FALSE, &error));
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	key = setup_recovery(alice);
	g_assert_null(server->backup);

	/* the next run: the storage is locked.  The batch with the account data
	 * is applied first (the next poll is here): this server does not answer
	 * an old token again, so a quit before that would lose it */
	TH_WAIT_UNTIL(server->polls->len > 0);
	party_quit(alice, config);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_has_secret_storage(alice->security));
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));

	/* 1. cancelled: no backup whose key only this session has */
	g_clear_pointer(&alice->prompt->answer, g_free);
	alice->prompt->asked = 0;
	RUN_OP(alice->security, lattice_security_center_enable_backup_async(alice->security, NULL, op_done, &r_), ok,
	       &error);
	g_assert_false(ok);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_assert_cmpuint(alice->prompt->asked, ==, 1);
	g_assert_null(server->backup);

	/* 2. the recovery key: on, and the key is where it belongs */
	alice->prompt->answer = g_strdup(key);
	RUN_OP(alice->security, lattice_security_center_enable_backup_async(alice->security, NULL, op_done, &r_), ok,
	       &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpuint(alice->prompt->asked, ==, 2);
	g_assert_nonnull(server->backup);
	g_assert_cmpint(lattice_security_center_get_backup_key_storage(alice->security), ==,
	                LATTICE_BACKUP_KEY_STORAGE_STORED);
	g_assert_true(json_object_has_member(json_object_get_object_member(server->account_data, TH_ALICE),
	                                     "m.megolm_backup.v1"));

	/* 3. a new session with the recovery key alone */
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "after the restart", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(server->backup_keys != NULL && json_object_has_member(server->backup_keys, "rooms"));
	g_clear_object(&controller);
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	TH_WAIT_UNTIL(find_body(alice2, E2_ROOM, "after the restart") != NULL);
	g_assert_cmpint(lattice_security_center_get_backup_key_storage(alice2->security), ==,
	                LATTICE_BACKUP_KEY_STORAGE_STORED);

	lattice_secret_free(key);
	party_free(alice);
	party_free(alice2);
	e2_server_free(server);
}

/* ── what an earlier run did not send, and clear text ────────────────── */

/* The account's only room with held messages, or NULL. */
static LatticeHeldRoom *
only_held(
	Party *p
){
	GListModel *rooms = lattice_account_get_held_rooms(p->account);

	return g_list_model_get_n_items(rooms) == 1 ? g_list_model_get_item(rooms, 0) : NULL;
}

/* Whether that is the only room, with @n of them. */
static gboolean
holds(
	Party *p,
	guint  n
){
	g_autoptr(LatticeHeldRoom) held = only_held(p);

	return held != NULL && lattice_held_room_get_n_messages(held) == n;
}

/*
 * test_held_messages:
 *
 * Messages lattice could not send before it ended are there after the
 * restart, marked, and wait for the user: the account lists their room,
 * and they are sent or dropped, one or all, never by themselves.
 */
static void
test_held_messages(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeHeldRoom) held = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = NULL;
	LatticeTimelineItem *item;
	Party *alice;
	guint events;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_account_get_held_rooms(alice->account)), ==, 0);
	controller = party_controller(alice, E2_ROOM);
	server->sends_down = TRUE;
	g_assert_true(lattice_chat_controller_send_text(controller, "one", NULL, &error));
	g_assert_true(lattice_chat_controller_send_text(controller, "two", NULL, &error));
	g_assert_true(lattice_chat_controller_send_text(controller, "three", NULL, &error));
	g_assert_no_error(error);
	/* the first was tried; the others wait behind it */
	TH_WAIT_UNTIL(server->sends_tried > 0);
	g_clear_object(&controller);
	events = json_array_get_length(e2_array(e2_child(server->rooms, E2_ROOM), "events"));

	/* the next run: nothing goes out by itself */
	server->sends_down = FALSE;
	party_quit(alice, config);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL((held = only_held(alice)) != NULL);
	g_assert_cmpstr(lattice_held_room_get_room_id(held), ==, E2_ROOM);
	g_assert_cmpuint(lattice_held_room_get_n_messages(held), ==, 3);
	g_assert_cmpuint(lattice_held_room_get_n_maybe_sent(held), ==, 1);
	line = lattice_held_room_describe(held);
	g_assert_cmpstr(line, ==, "3 messages were not sent before lattice closed; 1 of them may have been sent already");
	g_clear_object(&held);
	controller = party_controller(alice, E2_ROOM);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "three") != NULL);
	item = find_body(alice, E2_ROOM, "one");
	g_assert_nonnull(item);
	TH_WAIT_UNTIL(lattice_timeline_item_get_held(item) == LATTICE_HELD_STATE_MAYBE_SENT);
	g_assert_cmpint(lattice_timeline_item_get_send_state(item), ==, LATTICE_SEND_STATE_FAILED);
	item = find_body(alice, E2_ROOM, "two");
	g_assert_cmpint(lattice_timeline_item_get_held(item), ==, LATTICE_HELD_STATE_UNSENT);
	th_spin(100);
	g_assert_cmpuint(json_array_get_length(e2_array(e2_child(server->rooms, E2_ROOM), "events")), ==, events);

	/* one dropped, one sent */
	g_assert_true(lattice_chat_controller_discard(controller, lattice_timeline_item_get_txn_id(item), &error));
	TH_WAIT_UNTIL(holds(alice, 2));
	item = find_body(alice, E2_ROOM, "one");
	g_assert_true(lattice_chat_controller_retry(controller, lattice_timeline_item_get_txn_id(item), &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(json_array_get_length(e2_array(e2_child(server->rooms, E2_ROOM), "events")) == events + 1);
	TH_WAIT_UNTIL(lattice_timeline_item_get_held(find_body(alice, E2_ROOM, "one")) == LATTICE_HELD_STATE_NONE);
	TH_WAIT_UNTIL(holds(alice, 1));

	/* the rest of the room */
	g_assert_false(lattice_account_send_held(alice->account, "!other:x", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	g_assert_true(lattice_account_send_held(alice->account, E2_ROOM, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(json_array_get_length(e2_array(e2_child(server->rooms, E2_ROOM), "events")) == events + 2);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_account_get_held_rooms(alice->account)) == 0);
	g_assert_null(find_body(alice, E2_ROOM, "two"));

	/* and dropping them all */
	server->sends_down = TRUE;
	g_assert_true(lattice_chat_controller_send_text(controller, "four", NULL, &error));
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "four") != NULL);
	th_spin(50);
	g_clear_object(&controller);
	party_quit(alice, config);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_account_get_held_rooms(alice->account)) == 1);
	controller = party_controller(alice, E2_ROOM);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "four") != NULL);
	g_assert_true(lattice_account_discard_held(alice->account, NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_account_get_held_rooms(alice->account)) == 0);
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "four") == NULL);
	g_assert_false(lattice_account_discard_held(alice->account, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);

	g_clear_object(&controller);
	party_free(alice);
	e2_server_free(server);
}

/*
 * test_cleartext_warning:
 *
 * A message in clear text in an encrypted room is marked, also when the
 * homeserver says it is older than the encryption but puts it after
 * encrypted messages.  What is encrypted, what is no message, and what was
 * written before the encryption are not.
 */
static void
test_cleartext_warning(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;
	Party *alice;
	guint i;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };
	static const gchar *const bodies[] = { "from now", "from long ago" };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "a secret", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "a secret")) != NULL &&
	              lattice_timeline_item_get_event_id(item) != NULL && lattice_timeline_item_get_encrypted(item));
	g_assert_false(lattice_timeline_item_get_cleartext_warning(item));

	for (i = 0; i < G_N_ELEMENTS(bodies); i++)
	{
		JsonObject *event = json_object_new();
		JsonObject *content = json_object_new();
		g_autofree gchar *id = g_strdup_printf("$plain%u", i);

		json_object_set_string_member(content, "msgtype", "m.text");
		json_object_set_string_member(content, "body", bodies[i]);
		json_object_set_string_member(event, "event_id", id);
		json_object_set_string_member(event, "type", "m.room.message");
		json_object_set_string_member(event, "sender", TH_ALICE);
		json_object_set_int_member(event, "origin_server_ts", i == 0 ? g_get_real_time() / 1000 + 60000 : 1000);
		json_object_set_object_member(event, "content", content);
		json_array_add_object_element(e2_array(e2_child(server->rooms, E2_ROOM), "events"), event);
		e2_kick(server);
		TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, bodies[i])) != NULL);
		g_assert_true(lattice_timeline_item_get_cleartext_warning(item));
		g_assert_false(lattice_timeline_item_get_encrypted(item));
		g_assert_nonnull(strstr(lattice_timeline_item_get_verification_detail(item), "Not encrypted"));
	}
	g_assert_false(lattice_timeline_item_get_cleartext_warning(find_body(alice, E2_ROOM, "a secret")));

	g_clear_object(&controller);
	party_free(alice);
	e2_server_free(server);
}

/* ── history from before a session ───────────────────────────────────── */

/* Whether @p knows @user_id's session @device_id (asking again if not). */
static gboolean
has_device(
	Party       *p,
	const gchar *user_id,
	const gchar *device_id
){
	GListModel *devices = lattice_security_center_get_devices(p->security, user_id);
	guint i;

	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) d = g_list_model_get_item(devices, i);

		if (g_strcmp0(lattice_device_get_device_id(d), device_id) == 0)
			return TRUE;
	}
	if (!lattice_security_center_get_busy(p->security))
		lattice_security_center_refresh_async(p->security, NULL, NULL, NULL);
	return FALSE;
}

/* Verifies @b's session @b_device from @a (both online), by SAS. */
static void
verify_own_session(
	Party       *a,
	Party       *b,
	const gchar *user_id,
	const gchar *b_device
){
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(GError) error = NULL;
	gulong id;

	/* @a must know the new session first */
	TH_WAIT_UNTIL(has_device(a, user_id, b_device));
	id = g_signal_connect(b->security, "verification-requested", G_CALLBACK(on_requested), &incoming);
	outgoing = lattice_security_center_verify_device(a->security, user_id, b_device, &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(incoming != NULL);
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY);
	g_assert_true(lattice_verification_session_start_sas(outgoing, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED);
	g_assert_true(lattice_verification_session_confirm(outgoing, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_verification_session_confirm(incoming, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_DONE &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_DONE);
	g_signal_handler_disconnect(b->security, id);
}

/*
 * test_own_trust:
 *
 * Contacts are trusted through our own identity.  Alice verified Bob with
 * her first session; her second shows him unverified until it is unlocked,
 * and then verified without a restart.  When she resets her identity there,
 * he is not verified any more, and her own reset is not reported to her as
 * a changed identity.
 */
static void
test_own_trust(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *bob_key = NULL;
	GAsyncResult *result = NULL;
	Party *alice;
	Party *alice2;
	Party *bob;
	gboolean ok;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(bob->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	key = setup_recovery(alice);
	bob_key = setup_recovery(bob);
	verify_own_session(alice, bob, TH_BOB, lattice_security_center_get_device_id(bob->security));
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_VERIFIED);

	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice2->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	TH_WAIT_UNTIL(has_device(alice2, TH_BOB, lattice_security_center_get_device_id(bob->security)));
	g_assert_true(room_flags(alice2, E2_ROOM) & LATTICE_ROOM_FLAGS_UNVERIFIED);
	/* has_device() asks for a refresh, and one operation runs at a time */
	th_catch_up();
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice2->security));
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	TH_WAIT_UNTIL(room_flags(alice2, E2_ROOM) & LATTICE_ROOM_FLAGS_VERIFIED);
	lattice_secret_free(g_steal_pointer(&key));
	lattice_secret_free(g_steal_pointer(&bob_key));

	lattice_security_center_setup_recovery_async(alice2->security, NULL, TRUE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(alice2->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	lattice_secret_free(g_steal_pointer(&key));
	TH_WAIT_UNTIL(room_flags(alice2, E2_ROOM) & LATTICE_ROOM_FLAGS_UNVERIFIED);
	th_catch_up();
	g_assert_false(room_flags(alice2, E2_ROOM) & LATTICE_ROOM_FLAGS_IDENTITY_CHANGED);

	party_free(alice);
	party_free(alice2);
	party_free(bob);
	e2_server_free(server);
}

/*
 * test_history_before_session:
 *
 * The bug report: a new session showed only messages from after it
 * existed, while Element read the older ones.  Alice backs her keys up
 * and writes; a second session sees "Unable to decrypt", with a reason
 * that says how to get the key.  Verifying it with the first session
 * sends it the backup key, and the backup is restored by itself
 * (security.key_backup_auto_restore): the message reads.  A third
 * session with the automatic restore off gets the key the same way; its
 * old message stays unreadable until "Retry decryption", which asks the
 * backup for that one key (GET /room_keys/keys/{room}/{session}).
 */
static void
test_history_before_session(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeConfig) manual = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	LatticeTimelineItem *item;
	GAsyncResult *result;
	Party *alice;
	Party *alice2;
	Party *alice3;
	guint lookups;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	result = NULL;
	lattice_security_center_setup_recovery_async(alice->security, "a long and memorable passphrase", FALSE, NULL,
	                                             op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(alice->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(alice->security) == LATTICE_KEY_BACKUP_ENABLED);
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "from before", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(server->backup_keys != NULL && json_object_has_member(server->backup_keys, "rooms"));

	/* 1. a new session: unreadable, and it says how to get the key */
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	TH_WAIT_UNTIL((item = find_body(alice2, E2_ROOM, "Unable to decrypt this message")) != NULL);
	g_assert_nonnull(strstr(lattice_timeline_item_get_verification_detail(item), "restore your key backup"));
	/* no backup key: Retry decryption has nothing to ask */
	g_assert_false(lattice_account_retry_decryption(alice2->account, E2_ROOM,
	                                                lattice_timeline_item_get_event_id(item)));

	/* 2. verified by the first session: the backup key arrives, the backup
	 *    is restored by itself, the message reads */
	verify_own_session(alice, alice2, TH_ALICE, "ALICE2");
	TH_WAIT_UNTIL(lattice_security_center_get_restored_keys(alice2->security) >= 1);
	TH_WAIT_UNTIL((item = find_body(alice2, E2_ROOM, "from before")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNTRUSTED_FORWARDED);

	/* 3. the automatic restore off: Retry decryption asks the backup for
	 *    the one key */
	manual = e2_config_new(NULL);
	g_assert_true(lattice_config_set_boolean(manual, "security.key_backup_auto_restore", FALSE, &error));
	g_assert_no_error(error);
	alice3 = party_login(server, manual, "alice", "correct horse", NULL);
	party_wait_ready(alice3, E2_ROOM);
	TH_WAIT_UNTIL((item = find_body(alice3, E2_ROOM, "Unable to decrypt this message")) != NULL);
	verify_own_session(alice, alice3, TH_ALICE, "ALICE3");
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(alice3->security) == LATTICE_KEY_BACKUP_ENABLED);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice3->security), ==, 0);
	g_assert_null(find_body(alice3, E2_ROOM, "from before"));
	lookups = th_count_prefix(server->th, "GET", "/_matrix/client/v3/room_keys/keys/");
	item = find_body(alice3, E2_ROOM, "Unable to decrypt this message");
	g_assert_nonnull(item);
	g_assert_true(lattice_account_retry_decryption(alice3->account, E2_ROOM,
	                                               lattice_timeline_item_get_event_id(item)));
	TH_WAIT_UNTIL(find_body(alice3, E2_ROOM, "from before") != NULL);
	g_assert_cmpuint(th_count_prefix(server->th, "GET", "/_matrix/client/v3/room_keys/keys/"), ==, lookups + 1);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice3->security), ==, 0);

	lattice_secret_free(g_steal_pointer(&key));
	party_free(alice);
	party_free(alice2);
	party_free(alice3);
	e2_server_free(server);
}

/*
 * test_send_later_quit:
 *
 * A message scheduled just before quitting is not lost: the list is
 * written when the account stops, even though its 200 ms save had not
 * run yet and something still holds the account (so it is not disposed,
 * which used to be the only other moment it was written).
 */
static void
test_send_later_quit(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GObject) secrets = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	LatticeAccountManager *again;
	LatticeAccount *lingering;
	LatticeAccount *account;
	GListModel *list;
	GAsyncResult *result;
	Party *alice;
	gint64 until;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	secrets = G_OBJECT(matrix_secret_store_memory_new());
	alice = party_login(server, config, "alice", "correct horse", secrets);
	party_wait_ready(alice, E2_ROOM);
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "last thing before quitting",
	                                                    g_get_real_time() / 1000 + 3 * 3600 * 1000, &error));
	g_assert_no_error(error);

	/* quit at once: no time for the save, and the account lives on */
	dir = g_strdup(alice->dir);
	lingering = g_object_ref(alice->account);
	g_clear_object(&controller);
	lattice_account_manager_stop_all(alice->manager);
	g_clear_object(&alice->account);
	g_clear_object(&alice->manager);
	lattice_io_flush();

	again = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(again, dir);
	g_assert_true(lattice_account_manager_set_secret_store(again, secrets, &error));
	result = NULL;
	lattice_account_manager_load_async(again, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(again, result, &error));
	g_object_unref(result);
	account = lattice_account_manager_get_active(again);
	g_assert_nonnull(account);
	until = g_get_monotonic_time() + TH_WAIT_US;
	while (((list = lattice_account_get_scheduled_messages(account)) == NULL || g_list_model_get_n_items(list) < 1) &&
	       g_get_monotonic_time() < until)
	{
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(500);
	}
	if (list == NULL || g_list_model_get_n_items(list) != 1)
		g_error("after quitting %u scheduled messages came back, not 1", list != NULL ? g_list_model_get_n_items(list) : 0);
	{
		g_autoptr(LatticeScheduledMessage) kept = g_list_model_get_item(list, 0);

		g_assert_cmpstr(lattice_scheduled_message_get_body(kept), ==, "last thing before quitting");
	}
	lattice_account_manager_stop_all(again);
	g_object_unref(again);
	g_object_unref(lingering);
	g_free(alice->dir);
	alice->dir = NULL;
	party_free(alice);
	e2_server_free(server);
}

/*
 * test_send_later_gate:
 *
 * Scheduling goes through the same unverified-session gate as sending:
 * with Bob's session unverified it asks first and keeps nothing; once
 * accepted, the message is scheduled.
 */
static void
test_send_later_gate(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *list;
	Party *alice;
	Party *bob;
	gint64 later = g_get_real_time() / 1000 + 2 * 3600 * 1000;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	controller = party_controller(alice, E2_ROOM);
	list = lattice_account_get_scheduled_messages(alice->account);

	g_assert_false(lattice_chat_controller_schedule_text(controller, "held back", later, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	g_assert_nonnull(lattice_chat_controller_get_unverified(controller));
	th_spin(50);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 0);

	lattice_chat_controller_accept_unverified(controller);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "held back", later, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(g_list_model_get_n_items(list) == 1);

	g_clear_object(&controller);
	party_free(bob);
	party_free(alice);
	e2_server_free(server);
}

/*
 * test_send_later_gate_closed:
 *
 * A scheduled message whose room has no composer open when it goes out
 * passes the same gate: scheduled while the warning was off, sent ("send
 * now") with it on and Bob's session unverified, it fails with the
 * question instead of going out.
 */
static void
test_send_later_gate_closed(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeScheduledMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *list;
	Party *alice;
	Party *bob;
	guint sends;
	gint64 later = g_get_real_time() / 1000 + 2 * 3600 * 1000;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	controller = party_controller(alice, E2_ROOM);
	list = lattice_account_get_scheduled_messages(alice->account);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "held back", later, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(g_list_model_get_n_items(list) == 1);
	g_clear_object(&controller);

	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", TRUE, &error));
	message = g_list_model_get_item(list, 0);
	sends = th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/");
	(void)lattice_account_send_scheduled_now(alice->account, lattice_scheduled_message_get_id(message), &error);
	g_clear_error(&error);
	TH_WAIT_UNTIL(lattice_scheduled_message_get_state(message) == LATTICE_SCHEDULED_STATE_FAILED);
	th_spin(50);
	g_assert_cmpuint(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/"), ==, sends);

	party_free(bob);
	party_free(alice);
	e2_server_free(server);
}

/*
 * test_lazy_members:
 *
 * With lazy-loaded members a room whose list is not complete never shows
 * the verified shield, and a message without a composer waits for the list
 * before its gate decides: Bob, whom no event of the room names, is found
 * and the message is held back for his session.
 */
static void
test_lazy_members(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(LatticeScheduledMessage) message = NULL;
	g_autoptr(GError) error = NULL;
	GListModel *list;
	Party *alice;
	Party *bob;
	gint64 later = g_get_real_time() / 1000 + 2 * 3600 * 1000;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };
	const gchar *members_path = "/_matrix/client/v3/rooms/" E2_ROOM "/members";

	server = e2_server_new();
	server->lazy_members = TRUE;
	e2_create_room(server, E2_ROOM, only_alice);
	json_array_add_string_element(e2_array(e2_child(server->rooms, E2_ROOM), "members"), TH_BOB);
	config = e2_config_new(NULL);
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(bob, NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_ENCRYPTED);
	th_catch_up();
	g_assert_false(room_flags(alice, E2_ROOM) & LATTICE_ROOM_FLAGS_VERIFIED);
	g_assert_cmpuint(th_count_prefix(server->th, "GET", members_path), ==, 0);

	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "for everybody", later, &error));
	g_assert_no_error(error);
	g_clear_object(&controller);
	list = lattice_account_get_scheduled_messages(alice->account);
	TH_WAIT_UNTIL(g_list_model_get_n_items(list) == 1);
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", TRUE, &error));
	message = g_list_model_get_item(list, 0);
	(void)lattice_account_send_scheduled_now(alice->account, lattice_scheduled_message_get_id(message), &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_scheduled_message_get_state(message) == LATTICE_SCHEDULED_STATE_FAILED);
	g_assert_cmpuint(th_count_prefix(server->th, "GET", members_path), >=, 1);
	g_assert_cmpuint(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/"), ==, 0);
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 1);

	party_free(bob);
	party_free(alice);
	e2_server_free(server);
}

/* ── send later across a restart ─────────────────────────────────────── */

/*
 * test_send_later_restart:
 *
 * A message kept by lattice (no MSC4140 on this server) survives a
 * restart in the account's encrypted store.  Restarted "later" (the
 * scheduler's test clock offset), one whose time passed while lattice was
 * closed is due-while-closed: not sent by itself, sent by "send now";
 * one still ahead waits.
 */
static void
test_send_later_restart(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GObject) secrets = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *dir = NULL;
	LatticeAccountManager *again;
	LatticeAccount *account;
	GListModel *list;
	GAsyncResult *result;
	Party *alice;
	gint64 now = g_get_real_time() / 1000;
	guint sends;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	secrets = G_OBJECT(matrix_secret_store_memory_new());
	alice = party_login(server, config, "alice", "correct horse", secrets);
	party_wait_ready(alice, E2_ROOM);
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "in two hours", now + 2 * 3600 * 1000, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_chat_controller_schedule_text(controller, "in two days", now + 48 * 3600 * 1000, &error));
	g_assert_no_error(error);
	list = lattice_account_get_scheduled_messages(alice->account);
	th_catch_up();
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 2);

	/* closed, then started three hours later: once the list was written
	 * (its save waits 200 ms to coalesce, then goes to the I/O thread);
	 * waiting only 30 ms left the write to the scheduler's shutdown
	 * flush, which under load intermittently lost the race with the
	 * restarted account's read */
	th_spin(400);
	lattice_io_flush();
	dir = g_strdup(alice->dir);
	g_clear_object(&controller);
	lattice_account_manager_stop_all(alice->manager);
	g_clear_object(&alice->account);
	g_clear_object(&alice->manager);
	lattice_io_flush();
	g_setenv("LATTICE_TEST_CLOCK_OFFSET_MS", "10800000", TRUE);
	sends = th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/");
	again = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(again, dir);
	g_assert_true(lattice_account_manager_set_secret_store(again, secrets, &error));
	result = NULL;
	lattice_account_manager_load_async(again, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(again, result, &error));
	g_object_unref(result);
	account = lattice_account_manager_get_active(again);
	g_assert_nonnull(account);
	{
		gint64 until = g_get_monotonic_time() + TH_WAIT_US;

		while (((list = lattice_account_get_scheduled_messages(account)) == NULL ||
		        g_list_model_get_n_items(list) < 2) && g_get_monotonic_time() < until)
		{
			if (!g_main_context_iteration(NULL, FALSE))
				g_usleep(500);
		}
		if (list == NULL || g_list_model_get_n_items(list) != 2)
			g_error("after the restart %u scheduled messages came back, not 2",
			        list != NULL ? g_list_model_get_n_items(list) : 0);
	}
	{
		g_autoptr(LatticeScheduledMessage) due = g_list_model_get_item(list, 0);
		g_autoptr(LatticeScheduledMessage) ahead = g_list_model_get_item(list, 1);
		g_autofree gchar *line = lattice_scheduled_message_describe(due);

		g_assert_cmpstr(lattice_scheduled_message_get_body(due), ==, "in two hours");
		g_assert_cmpint(lattice_scheduled_message_get_state(due), ==, LATTICE_SCHEDULED_STATE_OVERDUE);
		g_assert_nonnull(strstr(line, "due while lattice was closed"));
		g_assert_cmpint(lattice_scheduled_message_get_state(ahead), ==, LATTICE_SCHEDULED_STATE_WAITING);
		/* nothing sent by itself */
		th_spin(50);
		g_assert_cmpuint(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/"), ==, sends);
		/* sent now, on the user's word */
		TH_WAIT_UNTIL(lattice_account_get_room(account, E2_ROOM) != NULL);
		g_assert_true(lattice_account_send_scheduled_now(account, lattice_scheduled_message_get_id(due), &error));
		g_assert_no_error(error);
	}
	/* once the room's members are loaded, for the gate */
	TH_WAIT_UNTIL(g_list_model_get_n_items(list) == 1);
	TH_WAIT_UNTIL(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/rooms/") > sends);
	g_unsetenv("LATTICE_TEST_CLOCK_OFFSET_MS");
	lattice_account_manager_stop_all(again);
	g_object_unref(again);
	g_free(alice->dir);
	alice->dir = NULL;
	party_free(alice);
	e2_server_free(server);
}

/* ── key backup restore progress ─────────────────────────────────────── */

/* Puts @n fresh Megolm sessions into the server's backup for @room_id,
 * encrypted to the backup's public key as an upload would (public
 * matrix-glib API only), plus two broken entries. */
static void
fill_backup(
	E2Server    *server,
	const gchar *room_id,
	guint        n
){
	MatrixCryptoProvider *provider;
	JsonObject *sessions;
	const gchar *public_key;
	guint i;

	provider = matrix_crypto_provider_get_default();
	public_key = json_object_get_string_member(json_object_get_object_member(server->backup, "auth_data"),
	                                           "public_key");
	sessions = e2_child(e2_child(e2_child(server->backup_keys, "rooms"), room_id), "sessions");
	for (i = 0; i < n; i++)
	{
		g_autoptr(MatrixMegolmSession) outbound = NULL;
		g_autoptr(MatrixMegolmInboundSession) inbound = NULL;
		g_autoptr(JsonObject) plain = NULL;
		g_autoptr(GBytes) bytes = NULL;
		g_autofree gchar *session_key = NULL;
		g_autofree gchar *exported = NULL;
		g_autofree gchar *json = NULL;
		g_autofree gchar *id = NULL;
		g_autofree gchar *ciphertext = NULL;
		g_autofree gchar *mac = NULL;
		g_autofree gchar *ephemeral = NULL;
		JsonObject *data;
		JsonObject *entry;

		outbound = matrix_crypto_provider_create_megolm_session(provider, NULL);
		g_assert_nonnull(outbound);
		session_key = matrix_megolm_session_get_session_key(outbound, NULL);
		inbound = matrix_crypto_provider_create_megolm_inbound_session(provider, session_key, NULL);
		g_assert_nonnull(inbound);
		exported = matrix_megolm_inbound_session_export_at(inbound, 0, NULL);
		g_assert_nonnull(exported);
		plain = json_object_new();
		json_object_set_string_member(plain, "algorithm", "m.megolm.v1.aes-sha2");
		json_object_set_string_member(plain, "sender_key", "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA");
		json_object_set_object_member(plain, "sender_claimed_keys", json_object_new());
		json_object_set_array_member(plain, "forwarding_curve25519_key_chain", json_array_new());
		json_object_set_string_member(plain, "session_key", exported);
		{
			g_autoptr(JsonNode) node = json_node_init_object(json_node_alloc(), plain);

			json = json_to_string(node, FALSE);
		}
		bytes = g_bytes_new(json, strlen(json));
		g_assert_true(matrix_crypto_provider_pk_encrypt(provider, public_key, bytes, &ciphertext, &mac, &ephemeral,
		                                                NULL));
		data = json_object_new();
		json_object_set_string_member(data, "ciphertext", ciphertext);
		json_object_set_string_member(data, "mac", mac);
		json_object_set_string_member(data, "ephemeral", ephemeral);
		entry = json_object_new();
		json_object_set_int_member(entry, "first_message_index", 0);
		json_object_set_int_member(entry, "forwarded_count", 0);
		json_object_set_boolean_member(entry, "is_verified", FALSE);
		json_object_set_object_member(entry, "session_data", data);
		id = matrix_megolm_session_get_session_id(outbound);
		json_object_set_object_member(sessions, id, entry);
	}
	/* broken entries: counted as failed, never stopping the restore */
	json_object_set_int_member(sessions, "not-an-object", 7);
	json_object_set_object_member(sessions, "no-session-data", json_object_new());
}

typedef struct
{
	LatticeSecurityCenter *security;
	GArray                *fractions;   /* gdouble, every restore-progress change */
	guint                  went_on;     /* restoring FALSE -> TRUE */
	guint                  went_off;    /* restoring TRUE -> FALSE */
	gboolean               cancel;      /* cancel once something was imported */
	gboolean               cancelled;
} ProgressWatch;

static void
on_watch_progress(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ProgressWatch *w;
	gdouble fraction;

	w = user_data;
	fraction = lattice_security_center_get_restore_progress(w->security, NULL, NULL, NULL);
	g_array_append_val(w->fractions, fraction);
}

static void
on_watch_restoring(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ProgressWatch *w;

	w = user_data;
	if (lattice_security_center_is_restoring(w->security))
		w->went_on++;
	else
		w->went_off++;
}

static void
on_watch_imported(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ProgressWatch *w;
	guint imported;

	w = user_data;
	(void)lattice_security_center_get_restore_progress(w->security, NULL, &imported, NULL);
	if (w->cancel && !w->cancelled && imported > 0)
	{
		g_assert_true(lattice_security_center_cancel_restore(w->security));
		w->cancelled = TRUE;
	}
}

static void
watch_init(
	ProgressWatch         *w,
	LatticeSecurityCenter *security
){
	memset(w, 0, sizeof(*w));
	w->security = security;
	w->fractions = g_array_new(FALSE, FALSE, sizeof(gdouble));
	g_signal_connect(security, "notify::restore-progress", G_CALLBACK(on_watch_progress), w);
	g_signal_connect(security, "notify::restoring", G_CALLBACK(on_watch_restoring), w);
	g_signal_connect(security, "notify::restore-imported", G_CALLBACK(on_watch_imported), w);
}

static void
watch_clear(
	ProgressWatch *w
){
	g_signal_handlers_disconnect_by_data(w->security, w);
	g_array_unref(w->fractions);
}

static void
test_restore_progress(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	GAsyncResult *result;
	ProgressWatch watch;
	Party *alice;
	Party *alice2;
	Party *alice3;
	gboolean ok;
	gdouble last;
	guint total;
	guint imported;
	guint failed;
	guint i;
	static const gchar *const only_alice[] = { TH_ALICE, NULL };

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	result = NULL;
	lattice_security_center_setup_recovery_async(alice->security, NULL, FALSE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(alice->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	TH_WAIT_UNTIL(lattice_security_center_get_key_backup(alice->security) == LATTICE_KEY_BACKUP_ENABLED);
	fill_backup(server, E2_ROOM, 150);

	/* 1. A new session unlocks: the restore reports its progress. */
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice2->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	g_assert_false(lattice_security_center_cancel_restore(alice2->security));
	g_assert_false(lattice_security_center_is_restoring(alice2->security));
	watch_init(&watch, alice2->security);
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpuint(watch.went_on, ==, 1);
	g_assert_cmpuint(watch.went_off, ==, 1);
	g_assert_false(lattice_security_center_is_restoring(alice2->security));
	/* indeterminate first, then only growing, ending at 1.0, in several steps */
	g_assert_cmpuint(watch.fractions->len, >=, 4);
	last = -1.0;
	for (i = 0; i < watch.fractions->len; i++)
	{
		gdouble f = g_array_index(watch.fractions, gdouble, i);

		g_assert_cmpfloat(f, >=, last);
		g_assert_cmpfloat(f, <=, 1.0);
		last = f;
	}
	g_assert_cmpfloat(last, ==, 1.0);
	g_assert_cmpfloat(lattice_security_center_get_restore_progress(alice2->security, &total, &imported, &failed), ==,
	                  1.0);
	g_assert_cmpuint(failed, ==, 2);
	g_assert_cmpuint(imported, >=, 150);
	g_assert_cmpuint(total, ==, imported + failed);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice2->security), ==, imported);
	g_assert_nonnull(strstr(lattice_security_center_get_status_text(alice2->security), "2 could not be restored"));
	watch_clear(&watch);

	/* 2. A third session cancels midway: what came in stays, and says so. */
	alice3 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice3, NULL);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice3->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	watch_init(&watch, alice3->security);
	watch.cancel = TRUE;
	RUN_OP(alice3->security, lattice_security_center_unlock_async(alice3->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_false(ok);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_assert_true(watch.cancelled);
	g_assert_false(lattice_security_center_is_restoring(alice3->security));
	g_assert_false(lattice_security_center_cancel_restore(alice3->security));
	(void)lattice_security_center_get_restore_progress(alice3->security, &total, &imported, &failed);
	g_assert_cmpuint(imported, >, 0);
	g_assert_cmpuint(imported + failed, <, total);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice3->security), ==, imported);
	g_assert_true(g_str_has_prefix(lattice_security_center_get_status_text(alice3->security), "Restore cancelled"));
	/* the unlock itself happened before the restore */
	g_assert_cmpint(lattice_security_center_get_cross_signing(alice3->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	watch_clear(&watch);
	/* and it stays cancelled: the backup key that came with the unlock does
	 * not start the automatic restore behind it */
	th_spin(200);
	g_assert_false(lattice_security_center_is_restoring(alice3->security));
	g_assert_false(lattice_security_center_get_busy(alice3->security));
	g_assert_cmpuint(lattice_security_center_get_restored_keys(alice3->security), ==, imported);
	g_assert_true(g_str_has_prefix(lattice_security_center_get_status_text(alice3->security), "Restore cancelled"));

	lattice_secret_free(g_steal_pointer(&key));
	party_free(alice);
	party_free(alice2);
	party_free(alice3);
	e2_server_free(server);
}

/* ── sessions: list, rename, sign out ────────────────────────────────── */

static void
test_devices(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeDevice) first = NULL;
	GListModel *devices;
	Party *alice;
	Party *other;
	gboolean ok;
	guint i;

	server = e2_server_new();
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	other = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, NULL);
	party_wait_ready(other, NULL);

	RUN_OP(alice->security, lattice_security_center_refresh_async(alice->security, NULL, op_done, &r_), ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	devices = lattice_security_center_get_devices(alice->security, NULL);
	TH_WAIT_UNTIL(g_list_model_get_n_items(devices) == 2);
	first = g_list_model_get_item(devices, 0);
	g_assert_true(lattice_device_get_is_current(first));
	g_assert_cmpstr(lattice_device_get_device_id(first), ==, "ALICE1");
	g_assert_cmpint(lattice_device_get_last_seen(first), >, 0);
	g_assert_nonnull(lattice_device_get_fingerprint(first));

	/* rename the other session (names are cleaned) */
	RUN_OP(alice->security,
	       lattice_security_center_rename_device_async(alice->security, "ALICE2", "Work\x07 laptop", NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) d = g_list_model_get_item(devices, i);

		if (g_strcmp0(lattice_device_get_device_id(d), "ALICE2") == 0)
			g_assert_cmpstr(lattice_device_get_display_name(d), ==, "Work laptop");
	}

	/* the current session is never deleted from here */
	RUN_OP(alice->security, lattice_security_center_delete_device_async(alice->security, "ALICE1", NULL, op_done, &r_),
	       ok, &error);
	g_assert_false(ok);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);

	/* signing out the other one asks for the password (UIA) */
	RUN_OP(alice->security, lattice_security_center_delete_device_async(alice->security, "ALICE2", NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_cmpuint(alice->prompt->asked, ==, 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(devices) == 1);

	party_free(other);
	party_free(alice);
	e2_server_free(server);
}

/* ── encrypted media reaches the frontend API decrypted ──────────────── */

static const guint8 tiny_png[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
	0x00, 0x06, 0x00, 0x00, 0x00, 0x04, 0x08, 0x06, 0x00, 0x00, 0x00, 0xad, 0x04, 0x4e, 0x43, 0x00, 0x00, 0x00,
	0x24, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x38, 0xc1, 0x20, 0xf7, 0x1f, 0x1b, 0x66, 0x38, 0xa1, 0x21,
	0xf7, 0x1f, 0x1b, 0x66, 0x38, 0x11, 0x20, 0xf7, 0x1f, 0x1b, 0x66, 0x38, 0x51, 0x21, 0xf7, 0x1f, 0x1b, 0x06,
	0x00, 0x80, 0x17, 0x33, 0x19, 0x68, 0x6b, 0x30, 0xb3, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae,
	0x42, 0x60, 0x82
};

/* The file at @address as @p's account downloads it, or @error. */
static GBytes *
download(
	Party        *p,
	const gchar  *address,
	GError      **error
){
	GAsyncResult *result = NULL;
	GBytes *bytes;

	lattice_account_download_media_async(p->account, address, 0, 0, NULL, mock_store_result, &result);
	mock_await(&result);
	bytes = lattice_account_download_media_finish(p->account, result, NULL, error);
	g_object_unref(result);
	return bytes;
}

/* An m.image of TH_ALICE whose file is @file. */
static JsonObject *
image_event(
	const gchar         *event_id,
	const gchar         *name,
	MatrixEncryptedFile *file
){
	JsonObject *event = json_object_new();
	JsonObject *content = json_object_new();

	json_object_set_string_member(content, "msgtype", "m.image");
	json_object_set_string_member(content, "body", name);
	json_object_set_object_member(content, "file", matrix_encrypted_file_to_json(file));
	json_object_set_string_member(event, "event_id", event_id);
	json_object_set_string_member(event, "type", "m.room.message");
	json_object_set_string_member(event, "room_id", E2_ROOM);
	json_object_set_string_member(event, "sender", TH_ALICE);
	json_object_set_int_member(event, "origin_server_ts", g_get_real_time() / 1000);
	json_object_set_object_member(event, "content", content);
	return event;
}

/*
 * The key of an attachment belongs to its message (S3D-01, S3D-02): an
 * event naming @address' file with another key does not break it, the bare
 * URI is still an ordinary file, and an attachment no timeline has loaded
 * opens once its message was fetched.
 */
static void
check_media_keys(
	E2Server    *server,
	Party       *bob,
	const gchar *address
){
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) png = g_bytes_new_static(tiny_png, sizeof tiny_png);
	g_autoptr(GBytes) other = NULL;
	g_autoptr(GBytes) mine = NULL;
	g_autoptr(GBytes) plain = NULL;
	g_autoptr(GBytes) fetched = NULL;
	g_autoptr(MatrixEncryptedFile) file = NULL;
	g_autoptr(MatrixEncryptedFile) lone = NULL;
	g_autoptr(LatticeEventData) data = NULL;
	g_autofree gchar *uri = g_strndup(address, strcspn(address, "#"));
	GAsyncResult *result = NULL;

	g_assert_cmpstr(uri, !=, address);
	file = matrix_encrypted_file_encrypt(png, &other, &error);
	g_assert_no_error(error);
	g_assert_true(matrix_encrypted_file_set_url(file, uri, &error));
	json_array_add_object_element(e2_array(e2_child(server->rooms, E2_ROOM), "events"),
	                              image_event("$spoiler", "spoiler.png", file));
	e2_kick(server);
	TH_WAIT_UNTIL(find_body(bob, E2_ROOM, "spoiler.png") != NULL);
	mine = download(bob, address, &error);
	g_assert_no_error(error);
	g_assert_true(g_bytes_equal(mine, png));
	plain = download(bob, uri, &error);
	g_assert_no_error(error);
	g_assert_false(g_bytes_equal(plain, png));

	/* a message by itself */
	g_clear_pointer(&other, g_bytes_unref);
	lone = matrix_encrypted_file_encrypt(png, &other, &error);
	g_assert_no_error(error);
	g_assert_true(matrix_encrypted_file_set_url(lone, "mxc://mock.test/lone", &error));
	g_hash_table_replace(server->media, g_strdup("lone"), g_bytes_ref(other));
	server->context_event = image_event("$lone", "lone.png", lone);
	lattice_account_fetch_event_async(bob->account, E2_ROOM, "$lone", NULL, mock_store_result, &result);
	mock_await(&result);
	data = lattice_account_fetch_event_finish(bob->account, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	fetched = download(bob, data->media_mxc, &error);
	g_assert_no_error(error);
	g_assert_true(g_bytes_equal(fetched, png));
}

static void
test_encrypted_media(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GBytes) rgba = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *mimetype = NULL;
	LatticeTimelineItem *item;
	GAsyncResult *result;
	Party *alice;
	Party *bob;
	guint w;
	guint h;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);

	path = g_build_filename(g_get_tmp_dir(), "pixel.png", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)tiny_png, sizeof tiny_png, NULL));
	controller = party_controller(alice, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_attachment(controller, path, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(bob, E2_ROOM, "pixel.png")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_nonnull(lattice_timeline_item_get_media_mxc(item));
	/* the server only ever held ciphertext */
	g_assert_null(memmem(g_bytes_get_data(server->th->last_upload, NULL), g_bytes_get_size(server->th->last_upload),
	                     "IHDR", 4));

	result = NULL;
	lattice_account_download_media_async(bob->account, lattice_timeline_item_get_media_mxc(item), 64, 64, NULL,
	                                     mock_store_result, &result);
	mock_await(&result);
	bytes = lattice_account_download_media_finish(bob->account, result, &mimetype, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_nonnull(bytes);
	g_assert_cmpstr(mimetype, ==, "image/png");
	g_assert_nonnull(memmem(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes), "IHDR", 4));

	check_media_keys(server, bob, lattice_timeline_item_get_media_mxc(item));

	/* decoded for display by the library, bounded */
	rgba = lattice_media_decode_image(bytes, 64, 64, &w, &h, &error);
	if (lattice_media_can_decode())
	{
		g_assert_no_error(error);
		g_assert_cmpuint(w, ==, 6);
		g_assert_cmpuint(h, ==, 4);
		g_assert_cmpuint(g_bytes_get_size(rgba), ==, 6 * 4 * 4);
	}
	else
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_unlink(path);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── decoding untrusted images ───────────────────────────────────────── */

static void
test_decode_negative(void)
{
	g_autoptr(GBytes) junk = NULL;
	g_autoptr(GBytes) png = NULL;
	g_autoptr(GBytes) out = NULL;
	g_autoptr(GError) error = NULL;
	guint w;
	guint h;
	guint8 *cut;

	junk = g_bytes_new_static("GIF89a not really", 17);
	g_assert_null(lattice_media_decode_image(junk, 32, 32, &w, &h, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	g_clear_pointer(&junk, g_bytes_unref);
	junk = g_bytes_new_static("plain text", 10);
	g_assert_null(lattice_media_decode_image(junk, 32, 32, &w, &h, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	/* a truncated PNG */
	cut = g_memdup2(tiny_png, 40);
	png = g_bytes_new_take(cut, 40);
	g_assert_null(lattice_media_decode_image(png, 32, 32, &w, &h, &error));
	g_assert_nonnull(error);
	g_clear_error(&error);
	/* scaled down to the box */
	g_clear_pointer(&png, g_bytes_unref);
	png = g_bytes_new_static(tiny_png, sizeof tiny_png);
	out = lattice_media_decode_image(png, 3, 3, &w, &h, &error);
	if (lattice_media_can_decode())
	{
		g_assert_no_error(error);
		g_assert_cmpuint(w, <=, 3);
		g_assert_cmpuint(h, <=, 3);
	}
}

/* ── QR module bitmaps ───────────────────────────────────────────────── */

static void
test_qr(void)
{
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GBytes) modules = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) empty = NULL;
	const guint8 *m;
	gsize len;
	guint width;
	guint dark;
	gsize i;

	payload = g_bytes_new_static("MATRIX\x02\x00\x00\x0f$flow:example.org", 26);
	modules = lattice_qr_encode(payload, &width, &error);
	if (!lattice_qr_is_supported())
	{
		g_assert_null(modules);
		g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
		g_test_skip("built without libqrencode (QRENCODE=0)");
		return;
	}
	g_assert_no_error(error);
	g_assert_nonnull(modules);
	g_assert_cmpuint(width, >=, 21);
	g_assert_cmpuint((width - 17) % 4, ==, 0);
	m = g_bytes_get_data(modules, &len);
	g_assert_cmpuint(len, ==, (gsize)width * width);
	dark = 0;
	for (i = 0; i < len; i++)
	{
		g_assert_true(m[i] == 0 || m[i] == 1);
		dark += m[i];
	}
	g_assert_cmpuint(dark, >, len / 4);
	g_assert_cmpuint(dark, <, len * 3 / 4);
	/* the finder pattern: the top-left corner is dark, (1,1) light, (2,2) dark */
	g_assert_cmpuint(m[0], ==, 1);
	g_assert_cmpuint(m[width + 1], ==, 0);
	g_assert_cmpuint(m[2 * width + 2], ==, 1);

	empty = g_bytes_new_static("", 0);
	g_assert_null(lattice_qr_encode(empty, &width, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
}

/* The QR modules of @session, or NULL while the keys are not known yet. */
static GBytes *
qr_modules_or_null(
	LatticeVerificationSession *session,
	guint                      *width
){
	g_autoptr(GError) error = NULL;
	GBytes *modules;

	modules = lattice_verification_session_get_qr_modules(session, width, &error);
	if (modules == NULL)
		g_assert_error(error, MATRIX_ERROR, MATRIX_ERROR_KEY);
	return modules;
}

/*
 * QR verification end to end: alice shows the code, its modules are drawn
 * into grayscale pixels and read back with the zbar decoder (binary mode),
 * and bob hands the bytes to lattice_verification_session_scan_qr().
 */
static void
test_qr_scan(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(GBytes) modules = NULL;
	g_autoptr(GBytes) payload = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree guint8 *px = NULL;
	const guint8 *m;
	guint width;
	guint side;
	guint x;
	guint y;
	Party *alice;
	Party *bob;

	if (!lattice_qr_is_supported() || !lattice_qr_can_decode())
	{
		g_test_skip("built without libqrencode or zbar");
		return;
	}
	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new("all");
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	/* a real account cannot simulate a request */
	g_assert_null(lattice_security_center_demo_request(alice->security, TH_BOB, "BOB2"));
	/* a QR code carries both sides' cross-signing keys: set them up */
	{
		Party *who[2];
		guint i;

		who[0] = alice;
		who[1] = bob;
		for (i = 0; i < 2; i++)
		{
			GAsyncResult *result = NULL;
			gchar *key;

			TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(who[i]->security) ==
			              LATTICE_CROSS_SIGNING_NOT_SET_UP);
			/* a new account: the "set up recovery" prompt, not "verify" */
			g_assert_true(lattice_security_center_needs_setup(who[i]->security));
			g_assert_false(lattice_security_center_needs_verification(who[i]->security));
			lattice_security_center_setup_recovery_async(who[i]->security, NULL, FALSE, NULL, op_done, &result);
			mock_await(&result);
			key = lattice_security_center_setup_recovery_finish(who[i]->security, result, &error);
			g_assert_no_error(error);
			TH_WAIT_UNTIL(!lattice_security_center_needs_setup(who[i]->security));
			lattice_secret_free(key);
			g_object_unref(result);
		}
	}
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) == 1);
	g_signal_connect(bob->security, "verification-requested", G_CALLBACK(on_requested), &incoming);
	outgoing = lattice_security_center_verify_device(alice->security, TH_BOB, "BOB2", &error);
	g_assert_no_error(error);
	TH_WAIT_UNTIL(incoming != NULL);
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_READY);
	g_assert_true(lattice_verification_session_can_show_qr(outgoing));
	g_assert_true(lattice_verification_session_can_scan_qr(incoming));

	/* alice's code, drawn 3 px per module with a 4-module quiet zone.
	 * It needs bob's master key, which reaches alice only with the
	 * device-list update after bob set up cross-signing: wait for it
	 * (bob's device was already known, so the wait above does not cover
	 * it, and slow builds raced here) */
	TH_WAIT_UNTIL((modules = qr_modules_or_null(outgoing, &width)) != NULL);
	m = g_bytes_get_data(modules, NULL);
	side = (width + 8) * 3;
	px = g_malloc(side * side);
	memset(px, 255, side * side);
	for (y = 0; y < side; y++)
		for (x = 0; x < side; x++)
		{
			guint mx = x / 3;
			guint my = y / 3;

			if (mx >= 4 && my >= 4 && mx < 4 + width && my < 4 + width && m[(my - 4) * width + (mx - 4)] != 0)
				px[y * side + x] = 0;
		}
	payload = lattice_qr_decode_gray(px, (gsize)side * side, side, side, side, &error);
	g_assert_no_error(error);
	g_assert_nonnull(payload);
	g_assert_cmpmem(g_bytes_get_data(payload, NULL), 6, "MATRIX", 6);

	/* bob scans: alice is asked whether bob reported success */
	g_assert_true(lattice_verification_session_scan_qr(incoming, payload, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_RECIPROCATED);
	g_assert_true(lattice_verification_session_confirm_reciprocation(outgoing, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_DONE &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_DONE);

	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/* ── SSO identity providers ──────────────────────────────────────────── */

static void
test_identity_providers(void)
{
	g_autoptr(GListModel) list = NULL;
	g_autoptr(LatticeIdentityProvider) idp = NULL;
	ThServer *th;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeAccountManager) manager = NULL;
	g_autoptr(LatticeHomeserver) homeserver = NULL;
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;
	GListModel *idps;
	static const gchar *const bad[] = {
		NULL, "", "not json", "[]", "{\"flows\":3}", "{\"flows\":[1,\"x\",null]}",
		"{\"flows\":[{\"type\":\"m.login.sso\",\"identity_providers\":{}}]}",
		"{\"flows\":[{\"type\":\"m.login.password\",\"identity_providers\":[{\"id\":\"x\",\"name\":\"X\"}]}]}",
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(bad); i++)
	{
		g_autoptr(GListModel) none = lattice_identity_providers_parse(bad[i]);

		g_assert_cmpuint(g_list_model_get_n_items(none), ==, 0);
	}

	list = lattice_identity_providers_parse(
		"{\"flows\":[{\"type\":\"m.login.password\"},{\"type\":\"m.login.sso\",\"identity_providers\":["
		"{\"id\":\"oidc-gitlab\",\"name\":\"GitLab\\u0007\",\"brand\":\"gitlab\",\"icon\":\"mxc://x.y/gl\"},"
		"{\"id\":\"oidc-gitlab\",\"name\":\"Duplicate\"},"
		"{\"id\":\"has space\",\"name\":\"Bad id\"},"
		"{\"name\":\"No id\"},"
		"{\"id\":\"forgejo\",\"icon\":\"https://tracker.example/pixel.png\"},"
		"{\"id\":\"\",\"name\":\"Empty\"},7]}]}");
	g_assert_cmpuint(g_list_model_get_n_items(list), ==, 2);
	idp = g_list_model_get_item(list, 0);
	g_assert_cmpstr(lattice_identity_provider_get_id(idp), ==, "oidc-gitlab");
	g_assert_cmpstr(lattice_identity_provider_get_name(idp), ==, "GitLab");
	g_assert_cmpstr(lattice_identity_provider_get_brand(idp), ==, "gitlab");
	g_assert_cmpstr(lattice_identity_provider_get_icon_mxc(idp), ==, "mxc://x.y/gl");
	g_clear_object(&idp);
	idp = g_list_model_get_item(list, 1);
	g_assert_cmpstr(lattice_identity_provider_get_name(idp), ==, "forgejo");
	g_assert_null(lattice_identity_provider_get_icon_mxc(idp));

	/* many providers are capped */
	{
		g_autoptr(GString) many = g_string_new("{\"flows\":[{\"type\":\"m.login.sso\",\"identity_providers\":[");
		g_autoptr(GListModel) capped = NULL;

		for (i = 0; i < 100; i++)
			g_string_append_printf(many, "%s{\"id\":\"idp%u\"}", i > 0 ? "," : "", i);
		g_string_append(many, "]}]}");
		capped = lattice_identity_providers_parse(many->str);
		g_assert_cmpuint(g_list_model_get_n_items(capped), ==, LATTICE_HOMESERVER_MAX_IDPS);
	}

	/* through a probe of the mock homeserver */
	th = th_server_new(FALSE);
	mock_homeserver_add_response(th->mock, "GET", "/_matrix/client/v3/login", 200,
	                             "{\"flows\":[{\"type\":\"m.login.password\"},{\"type\":\"m.login.sso\","
	                             "\"identity_providers\":[{\"id\":\"github\",\"name\":\"GitHub\"},"
	                             "{\"id\":\"gitlab\",\"name\":\"GitLab\"}]},{\"type\":\"m.login.token\"}]}",
	                             NULL, NULL);
	config = th_config_new();
	manager = lattice_account_manager_new(config);
	/* the mock answers its default GET /login (SSO without providers) first: one
	 * probe reads the flows and the providers in one request (matrix-glib) */
	result = NULL;
	lattice_account_manager_probe_async(manager, th_url(th), NULL, mock_store_result, &result);
	mock_await(&result);
	homeserver = lattice_account_manager_probe_finish(manager, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_true(lattice_homeserver_supports_sso(homeserver));
	g_assert_false(lattice_homeserver_supports_qr_login(homeserver));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_homeserver_get_identity_providers(homeserver)), ==, 0);
	g_clear_object(&homeserver);
	result = NULL;
	lattice_account_manager_probe_async(manager, th_url(th), NULL, mock_store_result, &result);
	mock_await(&result);
	homeserver = lattice_account_manager_probe_finish(manager, result, &error);
	g_object_unref(result);
	g_assert_no_error(error);
	g_assert_true(lattice_homeserver_supports_sso(homeserver));
	idps = lattice_homeserver_get_identity_providers(homeserver);
	g_assert_cmpuint(g_list_model_get_n_items(idps), ==, 2);
	th_server_free(th);
}

/* ── the offline demo's security center ──────────────────────────────── */

static void
test_demo_security(void)
{
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	g_autoptr(LatticeVerificationSession) session = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) emoji = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	LatticeSecurityCenter *security;
	GAsyncResult *result;
	gboolean ok;

	config = lattice_config_new();
	app = lattice_app_new(config);
	g_assert_null(lattice_app_get_security(app));
	lattice_app_activate_demo(app);
	security = lattice_app_get_security(app);
	g_assert_nonnull(security);
	g_assert_cmpint(lattice_security_center_get_crypto_state(security), ==, LATTICE_CRYPTO_STATE_READY);
	g_assert_cmpint(lattice_security_center_get_cross_signing(security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_false(lattice_security_center_needs_setup(security));
	g_assert_cmpuint(g_list_model_get_n_items(lattice_security_center_get_devices(security, NULL)), ==, 3);
	session = lattice_security_center_verify_device(security, LATTICE_DEMO_OWN_USER_ID, "PHONE7QX2", &error);
	g_assert_no_error(error);
	emoji = lattice_verification_session_get_emoji(session);
	g_assert_cmpuint(g_strv_length(emoji), ==, 7);
	g_assert_true(lattice_verification_session_confirm(session, &error));
	g_assert_cmpint(lattice_verification_session_get_state(session), ==, LATTICE_VERIFICATION_STATE_DONE);

	/* a simulated incoming request: the signal fires with a session that
	 * waits for this side, and accepting moves it on */
	{
		LatticeVerificationSession *incoming = NULL;
		LatticeVerificationSession *returned;

		g_signal_connect(security, "verification-requested", G_CALLBACK(on_requested), &incoming);
		returned = lattice_security_center_demo_request(security, "@alice:lattice.demo", "ALICEPHONE");
		g_signal_handlers_disconnect_by_data(security, &incoming);
		g_assert_nonnull(returned);
		g_assert_true(incoming == returned);
		g_assert_false(lattice_verification_session_get_is_self(incoming));
		g_assert_cmpint(lattice_verification_session_get_state(incoming), ==, LATTICE_VERIFICATION_STATE_REQUESTED);
		g_assert_true(lattice_verification_session_accept(incoming, &error));
		g_assert_no_error(error);
		g_assert_cmpint(lattice_verification_session_get_state(incoming), ==, LATTICE_VERIFICATION_STATE_READY);
		g_object_unref(incoming);
	}
	RUN_OP(security, lattice_security_center_refresh_async(security, NULL, op_done, &r_), ok, &error);
	g_assert_false(ok);
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_SUPPORTED);
	g_clear_error(&error);

	/* the demo's pretend restore: progress to the end, and cancellable */
	g_assert_false(lattice_security_center_cancel_restore(security));
	RUN_OP(security, lattice_security_center_restore_backup_async(security, NULL, NULL, op_done, &r_), ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	g_assert_false(lattice_security_center_is_restoring(security));
	g_assert_cmpfloat(lattice_security_center_get_restore_progress(security, NULL, NULL, NULL), ==, 1.0);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(security), ==, 1840);
	result = NULL;
	lattice_security_center_restore_backup_async(security, NULL, NULL, op_done, &result);
	g_assert_true(lattice_security_center_is_restoring(security));
	TH_WAIT_UNTIL(lattice_security_center_get_restore_progress(security, NULL, NULL, NULL) > 0.0);
	g_assert_true(lattice_security_center_cancel_restore(security));
	mock_await(&result);
	g_assert_false(lattice_security_center_finish(security, result, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
	g_clear_error(&error);
	g_object_unref(result);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(security), <, 1840);
	g_assert_cmpuint(lattice_security_center_get_restored_keys(security), >, 0);
	g_assert_true(g_str_has_prefix(lattice_security_center_get_status_text(security), "Restore cancelled"));

	/* the demo's Bob DM asks before sending */
	controller = lattice_app_get_chat_controller(app, "!dm-bob:lattice.demo");
	g_object_ref(controller);
	g_assert_false(lattice_chat_controller_send_text(controller, "hi", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(controller);
	g_assert_true(lattice_chat_controller_send_text(controller, "hi", NULL, &error));

	/* demo media: an image and avatars, generated */
	result = NULL;
	lattice_app_download_media_async(app, "mxc://lattice.demo/timeline-redesign", 320, 200, NULL, mock_store_result,
	                                 &result);
	mock_await(&result);
	{
		g_autofree gchar *mime = NULL;
		g_autoptr(GBytes) bytes = lattice_app_download_media_finish(app, result, &mime, &error);

		if (lattice_media_can_decode())
		{
			g_assert_no_error(error);
			g_assert_cmpstr(mime, ==, "image/png");
			g_assert_cmpuint(g_bytes_get_size(bytes), >, 1000);
		}
		g_clear_error(&error);
	}
	g_object_unref(result);
}

/*
 * Manual local trust: alice marks bob's session verified by typing its
 * fingerprint (grouped, with spaces), a wrong one changes nothing, and
 * she can block it and take that back; her own session is refused.
 */
static void
test_manual_trust(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *wrong = NULL;
	g_autofree gchar *right = NULL;
	g_autofree gchar *bob_device = NULL;
	Party *alice;
	Party *bob;
	GListModel *devices;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(alice->security, TH_BOB)) == 1);
	devices = lattice_security_center_get_devices(alice->security, TH_BOB);
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

		bob_device = g_strdup(lattice_device_get_device_id(device));
		right = g_strdup(lattice_device_get_fingerprint(device));
		g_assert_nonnull(right);
		g_assert_false(lattice_device_get_locally_verified(device));
	}
	wrong = g_strdup(right);
	wrong[0] = (wrong[0] == 'A') ? 'B' : 'A';

	/* a wrong fingerprint: refused, nothing changes */
	g_assert_false(lattice_security_center_verify_device_manually(alice->security, TH_BOB, bob_device, wrong, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	g_assert_false(lattice_security_center_verify_device_manually(alice->security, TH_BOB, bob_device, "", &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_DENIED);
	g_clear_error(&error);
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

		g_assert_false(lattice_device_get_locally_verified(device));
	}

	/* the right one, as shown (groups of four with spaces) */
	g_assert_true(lattice_security_center_verify_device_manually(alice->security, TH_BOB, bob_device, right, &error));
	g_assert_no_error(error);
	th_catch_up();
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

		g_assert_true(lattice_device_get_locally_verified(device));
	}

	/* blocked, then unblocked */
	g_assert_true(lattice_security_center_block_device(alice->security, TH_BOB, bob_device, TRUE, &error));
	th_catch_up();
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

		g_assert_true(lattice_device_get_blocked(device));
		g_assert_false(lattice_device_get_locally_verified(device));
	}
	g_assert_true(lattice_security_center_block_device(alice->security, TH_BOB, bob_device, FALSE, &error));
	th_catch_up();
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, 0);

		g_assert_false(lattice_device_get_blocked(device));
	}

	/* not for the own session, nor an unknown one */
	g_assert_false(lattice_security_center_block_device(alice->security, TH_ALICE,
	                                                    lattice_security_center_get_device_id(alice->security), TRUE,
	                                                    &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_INVALID);
	g_clear_error(&error);
	g_assert_false(lattice_security_center_block_device(alice->security, TH_BOB, "NOSUCH", TRUE, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NOT_FOUND);
	g_clear_error(&error);
	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/*
 * test_emoji_without_keys:
 *
 * Two sessions of one account match emoji while neither holds the
 * cross-signing keys: both trust the account, nobody signed them, and they
 * say so.  The recovery key on one of them is enough for both.
 */
static void
test_emoji_without_keys(void)
{
	static const gchar *const only_alice[] = { TH_ALICE, NULL };
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *summary = NULL;
	Party *first;
	Party *desk;
	Party *phone;
	gboolean ok;

	g_setenv("LATTICE_TEST_UNSIGNED_MS", "300", TRUE);
	server = e2_server_new();
	e2_create_room(server, E2_ROOM, only_alice);
	config = e2_config_new(NULL);
	first = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(first, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(first->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	key = setup_recovery(first);
	/* the session with the keys is away from here on */
	party_free(first);

	desk = party_login(server, config, "alice", "correct horse", NULL);
	phone = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(desk, E2_ROOM);
	party_wait_ready(phone, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(desk->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(phone->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	g_assert_false(lattice_security_center_is_unsigned(desk->security));
	verify_own_session(desk, phone, TH_ALICE, lattice_security_center_get_device_id(phone->security));

	/* "verified" was only half of it, and both say what is missing */
	TH_WAIT_UNTIL(lattice_security_center_is_unsigned(desk->security) &&
	              lattice_security_center_is_unsigned(phone->security));
	g_assert_true(lattice_security_center_needs_verification(desk->security));
	summary = lattice_security_center_dup_summary(desk->security);
	g_assert_nonnull(strstr(summary, "recovery key"));

	/* the key on the phone signs the phone, and the desk it matched */
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(phone->security));
	RUN_OP(phone->security, lattice_security_center_unlock_async(phone->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	TH_WAIT_UNTIL(!lattice_security_center_needs_verification(phone->security));
	TH_WAIT_UNTIL(!lattice_security_center_needs_verification(desk->security));
	g_assert_false(lattice_security_center_is_unsigned(desk->security));
	g_assert_cmpint(lattice_security_center_get_cross_signing(desk->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);

	g_unsetenv("LATTICE_TEST_UNSIGNED_MS");
	lattice_secret_free(g_steal_pointer(&key));
	party_free(desk);
	party_free(phone);
	e2_server_free(server);
}

/*
 * One session of alice trusts her identity, but the server has no
 * signature for it.  bob verified her, so his lattice gives his key to her
 * other session only: this one reads him with the backup's key ("sender
 * not confirmed").  It must not say "verified" then, and entering the
 * recovery key signs it: bob's next message is his.
 */
static void
test_unsigned_session(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *key = NULL;
	g_autofree gchar *bob_key = NULL;
	LatticeTimelineItem *item;
	JsonObject *signatures;
	GList *names;
	GList *l;
	Party *alice;
	Party *phone;
	Party *bob;
	gboolean ok;
	guint puts;
	guint tries = 0;

	g_setenv("LATTICE_TEST_UNSIGNED_MS", "300", TRUE);
	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = e2_config_new(NULL);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	bob = party_login(server, config, "bob", "battery staple", NULL);
	party_wait_ready(alice, E2_ROOM);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(alice->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(bob->security) == LATTICE_CROSS_SIGNING_NOT_SET_UP);
	/* alice last: the mock keeps one key backup for everybody */
	bob_key = setup_recovery(bob);
	key = setup_recovery(alice);
	phone = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(phone, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_cross_signing(phone->security) == LATTICE_CROSS_SIGNING_UNTRUSTED);
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(phone->security));
	RUN_OP(phone->security, lattice_security_center_unlock_async(phone->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	verify_own_session(phone, bob, TH_BOB, lattice_security_center_get_device_id(bob->security));
	TH_WAIT_UNTIL(lattice_security_center_get_user_trust(bob->security, TH_ALICE) == LATTICE_TRUST_LEVEL_VERIFIED);

	/* a signed session stays verified, however long it runs */
	th_spin(600);
	g_assert_cmpint(lattice_security_center_get_cross_signing(alice->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_cmpint(lattice_security_center_get_cross_signing(phone->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);

	/* the server loses the signature on alice's first session */
	signatures = json_object_get_object_member(server->device_keys, TH_ALICE);
	signatures = json_object_get_object_member(signatures, "ALICE1");
	signatures = json_object_get_object_member(json_object_get_object_member(signatures, "signatures"), TH_ALICE);
	names = json_object_get_members(signatures);
	for (l = names; l != NULL; l = l->next)
		if (strcmp(l->data, "ed25519:ALICE1") != 0)
			json_object_remove_member(signatures, l->data);
	g_list_free(names);
	e2_mark_changed(server, TH_ALICE);
	TH_WAIT_UNTIL(lattice_security_center_get_user_trust(bob->security, TH_ALICE) == LATTICE_TRUST_LEVEL_UNVERIFIED);
	RUN_OP(alice->security, lattice_security_center_refresh_async(alice->security, NULL, op_done, &r_), ok, &error);
	g_assert_no_error(error);

	/* bob writes: the key reaches this session by the backup alone, once
	 * the phone put it there */
	puts = th_count_prefix(server->th, "PUT", "/_matrix/client/v3/room_keys/keys");
	controller = party_controller(bob, E2_ROOM);
	g_assert_false(lattice_chat_controller_send_text(controller, "to the others", NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(controller);
	g_assert_true(lattice_chat_controller_send_text(controller, "to the others", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(phone, E2_ROOM, "to the others")) != NULL);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);
	TH_WAIT_UNTIL(th_count_prefix(server->th, "PUT", "/_matrix/client/v3/room_keys/keys") > puts);
	/* refused while an earlier lookup is on its way: asked until it reads */
	while (find_body(alice, E2_ROOM, "to the others") == NULL)
	{
		item = find_body(alice, E2_ROOM, "Unable to decrypt this message");
		if (item != NULL)
			lattice_account_retry_decryption(alice->account, E2_ROOM, lattice_timeline_item_get_event_id(item));
		th_spin(100);
		g_assert_cmpuint(++tries, <, 100);
	}
	item = find_body(alice, E2_ROOM, "to the others");
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNTRUSTED_FORWARDED);

	/* and it says that it needs verifying */
	TH_WAIT_UNTIL(lattice_security_center_needs_verification(alice->security));
	g_assert_cmpint(lattice_security_center_get_cross_signing(alice->security), ==, LATTICE_CROSS_SIGNING_UNTRUSTED);
	g_assert_false(lattice_security_center_needs_verification(phone->security));

	/* the recovery key signs it; the next message brings bob's own key,
	 * which vouches for the one before too */
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));
	RUN_OP(alice->security, lattice_security_center_unlock_async(alice->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	TH_WAIT_UNTIL(!lattice_security_center_needs_verification(alice->security));
	TH_WAIT_UNTIL(lattice_security_center_get_user_trust(bob->security, TH_ALICE) == LATTICE_TRUST_LEVEL_VERIFIED);
	g_assert_true(lattice_chat_controller_send_text(controller, "to all", NULL, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "to all")) != NULL &&
	              lattice_timeline_item_get_verification(item) == LATTICE_VERIFICATION_VERIFIED);
	TH_WAIT_UNTIL((item = find_body(alice, E2_ROOM, "to the others")) != NULL &&
	              lattice_timeline_item_get_verification(item) == LATTICE_VERIFICATION_VERIFIED);

	g_unsetenv("LATTICE_TEST_UNSIGNED_MS");
	lattice_secret_free(g_steal_pointer(&key));
	lattice_secret_free(g_steal_pointer(&bob_key));
	g_clear_object(&controller);
	party_free(alice);
	party_free(phone);
	party_free(bob);
	e2_server_free(server);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/e2ee/lifecycle", test_lifecycle);
	g_test_add_func("/e2ee/back-while-starting", test_back_while_starting);
	g_test_add_func("/e2ee/send-receive-policy", test_send_receive_policy);
	g_test_add_func("/e2ee/previews", test_previews);
	g_test_add_func("/e2ee/send-anyway-remembered", test_send_anyway_remembered);
	g_test_add_func("/e2ee/manual-trust", test_manual_trust);
	g_test_add_func("/e2ee/late-key-rerender", test_late_key_rerender);
	g_test_add_func("/e2ee/sas", test_sas);
	g_test_add_func("/e2ee/sas-mismatch", test_sas_mismatch);
	g_test_add_func("/e2ee/unencrypted-verification", test_unencrypted_verification);
	g_test_add_func("/e2ee/identity-reset", test_identity_reset);
	g_test_add_func("/e2ee/recovery", test_recovery);
	g_test_add_func("/e2ee/recovery-key-shown", test_recovery_key_shown);
	g_test_add_func("/e2ee/backup-after-restart", test_backup_after_restart);
	g_test_add_func("/e2ee/held-messages", test_held_messages);
	g_test_add_func("/e2ee/cleartext-warning", test_cleartext_warning);
	g_test_add_func("/e2ee/send-later-restart", test_send_later_restart);
	g_test_add_func("/e2ee/send-later-gate", test_send_later_gate);
	g_test_add_func("/e2ee/send-later-gate-closed", test_send_later_gate_closed);
	g_test_add_func("/e2ee/send-later-quit", test_send_later_quit);
	g_test_add_func("/e2ee/history-before-session", test_history_before_session);
	g_test_add_func("/e2ee/restore-progress", test_restore_progress);
	g_test_add_func("/e2ee/devices", test_devices);
	g_test_add_func("/e2ee/encrypted-media", test_encrypted_media);
	g_test_add_func("/e2ee/lazy-members", test_lazy_members);
	g_test_add_func("/e2ee/own-trust", test_own_trust);
	g_test_add_func("/e2ee/unsigned-session", test_unsigned_session);
	g_test_add_func("/e2ee/emoji-without-keys", test_emoji_without_keys);
	g_test_add_func("/e2ee/decode-negative", test_decode_negative);
	g_test_add_func("/e2ee/qr", test_qr);
	g_test_add_func("/e2ee/qr-scan", test_qr_scan);
	g_test_add_func("/e2ee/export-live", test_export_live);
	g_test_add_func("/e2ee/identity-providers", test_identity_providers);
	g_test_add_func("/e2ee/demo-security", test_demo_security);
	return g_test_run();
}
