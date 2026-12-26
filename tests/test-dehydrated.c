/* test-dehydrated.c - dehydrated devices (MSC3814) between lattice accounts
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * Real LatticeAccounts against the multi-device mock of lattice-test-e2ee.h
 * (127.0.0.1 only, with the MSC3814 endpoints ported from matrix-glib):
 *
 *   - security.dehydrated_device on: the state waits for recovery
 *     (NEEDS_SETUP), and once cross-signing and secret storage exist a
 *     dehydrated device is on the server (ACTIVE); the option off makes
 *     nothing;
 *   - a message sent while every session of alice is offline reaches the
 *     dehydrated device; a new sign-in first reports the key missing
 *     (NEEDS_KEY), the recovery key brings it, the room key is imported
 *     (rehydration) and the message decrypts; the device is replaced;
 *   - the dehydration key and the pickle are never in a file lattice
 *     wrote, the dehydrated device is not listed as a session, and the
 *     demo shows ACTIVE.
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

/* ── parties: one manager (process) and one account each ─────────────── */

typedef struct
{
	LatticeAccountManager *manager;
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
	th_use_daemon(server->th, p->manager);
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

/* ── tests ───────────────────────────────────────────────────────────── */

static LatticeConfig *
dehydrating_config(
	gboolean on
){
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;

	config = e2_config_new("all");
	g_assert_true(lattice_config_set_boolean(config, "security.dehydrated_device", on, &error));
	g_assert_true(lattice_config_set_boolean(config, "security.warn_unverified_devices", FALSE, &error));
	g_assert_no_error(error);
	return config;
}

static gchar *
setup_recovery(
	Party *p
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result;
	gchar *key;

	result = NULL;
	lattice_security_center_setup_recovery_async(p->security, NULL, FALSE, NULL, op_done, &result);
	mock_await(&result);
	key = lattice_security_center_setup_recovery_finish(p->security, result, &error);
	g_assert_no_error(error);
	g_object_unref(result);
	g_assert_nonnull(key);
	return key;
}

/* The option decides; recovery comes first. */
static void
test_toggle(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *summary = NULL;
	gchar *key;
	Party *alice;
	guint i;
	GListModel *devices;

	server = e2_server_new();
	config = dehydrating_config(FALSE);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, NULL);
	g_assert_true(lattice_config_needs_confirmation(config, "security.dehydrated_device", "true"));
	g_assert_false(lattice_config_needs_confirmation(config, "security.dehydrated_device", "false"));
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_OFF);

	/* on, but no cross-signing yet */
	g_assert_true(lattice_config_set_boolean(config, "security.dehydrated_device", TRUE, &error));
	th_catch_up();
	g_assert_cmpint(lattice_security_center_get_dehydrated_state(alice->security), ==,
	                LATTICE_DEHYDRATED_NEEDS_SETUP);
	summary = lattice_security_center_dup_dehydrated_summary(alice->security);
	g_assert_nonnull(strstr(summary, "recovery"));
	g_assert_false(json_object_has_member(server->dehydrated, TH_ALICE));

	/* recovery set up: the device appears */
	key = setup_recovery(alice);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
	g_assert_true(json_object_has_member(server->dehydrated, TH_ALICE));
	g_assert_cmpuint(th_count_prefix(server->th, "PUT", E2_DEHYDRATED_PATH), ==, 1);

	/* not one of the sessions the user manages */
	{
		GAsyncResult *result = NULL;

		lattice_security_center_refresh_async(alice->security, NULL, op_done, &result);
		mock_await(&result);
		g_assert_true(lattice_security_center_finish(alice->security, result, NULL));
		g_object_unref(result);
	}
	devices = lattice_security_center_get_devices(alice->security, TH_ALICE);
	for (i = 0; i < g_list_model_get_n_items(devices); i++)
	{
		g_autoptr(LatticeDevice) device = g_list_model_get_item(devices, i);
		const gchar *id = json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
		                                                "device_id");

		g_assert_cmpstr(lattice_device_get_device_id(device), !=, id);
	}

	/* nothing secret in a file: the recovery key, the pickle */
	{
		g_autoptr(GString) files = g_string_new(NULL);
		JsonObject *data = json_object_get_object_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
		                                                 "device_data");

		th_collect_files(alice->dir, files);
		th_collect_files(g_get_user_config_dir(), files);
		g_assert_null(strstr(files->str, key));
		g_assert_null(strstr(files->str, json_object_get_string_member(data, "device_pickle")));
	}

	/* the option off deletes the server's device and keeps the key */
	{
		JsonObject *ad = json_object_get_object_member(server->account_data, TH_ALICE);
		GAsyncResult *result = NULL;

		g_assert_true(json_object_has_member(ad, "org.matrix.msc3814"));
		g_assert_true(lattice_config_set_boolean(config, "security.dehydrated_device", FALSE, &error));
		TH_WAIT_UNTIL(!json_object_has_member(server->dehydrated, TH_ALICE));
		g_assert_cmpuint(th_count_prefix(server->th, "DELETE", E2_DEHYDRATED_PATH), ==, 1);
		TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_OFF);
		g_assert_cmpuint(json_object_get_size(json_object_get_object_member(ad, "org.matrix.msc3814")), >, 0);

		/* on again: a new device, the same key reused */
		g_assert_true(lattice_config_set_boolean(config, "security.dehydrated_device", TRUE, &error));
		TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
		g_assert_true(json_object_has_member(server->dehydrated, TH_ALICE));

		/* off and forget the key in one call: the option, the device, the secret */
		lattice_security_center_delete_dehydrated_async(alice->security, TRUE, NULL, op_done, &result);
		mock_await(&result);
		g_assert_true(lattice_security_center_finish(alice->security, result, &error));
		g_assert_no_error(error);
		g_clear_object(&result);
		g_assert_false(lattice_config_get_boolean(config, "security.dehydrated_device"));
		g_assert_false(json_object_has_member(server->dehydrated, TH_ALICE));
		g_assert_cmpuint(th_count_prefix(server->th, "DELETE", E2_DEHYDRATED_PATH), ==, 2);
		TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_OFF);
		th_spin(100);
		g_assert_cmpuint(th_count_prefix(server->th, "DELETE", E2_DEHYDRATED_PATH), ==, 2);
		ad = json_object_get_object_member(server->account_data, TH_ALICE);
		g_assert_cmpuint(json_object_get_size(json_object_get_object_member(ad, "org.matrix.msc3814")), ==, 0);
	}

	lattice_secret_free(key);
	party_free(alice);
	e2_server_free(server);
}

/* Offline, then a new sign-in: keys come from the dehydrated device. */
static void
test_rehydrate_offline_message(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeConfig) bob_config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first_id = NULL;
	gchar *key;
	Party *alice;
	Party *alice2;
	Party *bob;
	gboolean ok;
	guint before;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = dehydrating_config(TRUE);
	bob_config = dehydrating_config(FALSE);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	key = setup_recovery(alice);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
	first_id = g_strdup(json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
	                                                  "device_id"));

	/* every session of alice goes offline (the devices stay on the server) */
	party_free(alice);

	/* bob writes meanwhile: his key goes to alice's sessions and the dehydrated one */
	bob = party_login(server, bob_config, "bob", "battery staple", NULL);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) >= 1);
	th_spin(300);
	controller = party_controller(bob, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "while you were away", NULL, &error));
	g_assert_no_error(error);
	{
		g_autofree gchar *pair = e2_pair(TH_ALICE, first_id);

		TH_WAIT_UNTIL(json_object_has_member(server->inbox, pair));
	}

	/* a new sign-in: no key yet; the recovery key brings it */
	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice2->security) == LATTICE_DEHYDRATED_NEEDS_KEY);
	TH_WAIT_UNTIL(find_body(alice2, E2_ROOM, "Unable to decrypt this message") != NULL);
	before = th_count_prefix(server->th, "GET", E2_DEHYDRATED_PATH "/");
	RUN_OP(alice2->security, lattice_security_center_unlock_async(alice2->security, key, FALSE, NULL, op_done, &r_),
	       ok, &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	lattice_secret_free(key);

	/* rehydrated: the message decrypts and a fresh dehydrated device replaces the old one */
	TH_WAIT_UNTIL(find_body(alice2, E2_ROOM, "while you were away") != NULL);
	g_assert_cmpuint(th_count_prefix(server->th, "GET", E2_DEHYDRATED_PATH "/"), >, before);
	TH_WAIT_UNTIL(lattice_security_center_get_rehydrated_keys(alice2->security) >= 1);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice2->security) == LATTICE_DEHYDRATED_ACTIVE);
	g_assert_true(json_object_has_member(server->dehydrated, TH_ALICE));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
	                                              "device_id"), !=, first_id);

	party_free(alice2);
	party_free(bob);
	e2_server_free(server);
}

/* Ends @p's program (and the daemon, when there is one) and starts it
 * again from its data directory. */
static void
party_quit(
	E2Server      *server,
	Party         *p,
	LatticeConfig *config
){
	g_autoptr(GError) error = NULL;
	GAsyncResult *result = NULL;

	lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	g_clear_object(&p->manager);
	if (server->th->daemons != NULL)
		g_ptr_array_set_size(server->th->daemons, 0);
	lattice_io_flush();
	p->manager = lattice_account_manager_new(config);
	lattice_account_manager_set_data_dir(p->manager, p->dir);
	g_assert_true(lattice_account_manager_set_secret_store(p->manager, p->secrets, &error));
	lattice_account_manager_set_secret_prompt(p->manager, LATTICE_SECRET_PROMPT(p->prompt));
	th_use_daemon(server->th, p->manager);
	lattice_account_manager_load_async(p->manager, NULL, mock_store_result, &result);
	mock_await(&result);
	g_assert_true(lattice_account_manager_load_finish(p->manager, result, &error));
	g_assert_no_error(error);
	g_object_unref(result);
	p->account = g_object_ref(lattice_account_manager_get_active(p->manager));
	p->security = lattice_account_get_security(p->account);
}

/*
 * A dehydrated device needs its key in secret storage.  Turned on while
 * the storage is locked (after a restart) there is none, and none of it is
 * on the server; the unlock makes one, without a restart or another turn
 * of the option.
 */
static void
test_unlock_makes_device(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	LatticeDehydratedState state;
	gchar *key;
	Party *alice;
	gboolean ok;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = dehydrating_config(FALSE);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	key = setup_recovery(alice);
	TH_WAIT_UNTIL(!lattice_security_center_get_busy(alice->security));
	/* the batch with the account data is applied (the next poll is here):
	 * this server does not answer an old token again */
	TH_WAIT_UNTIL(server->polls->len > 0);
	party_quit(server, alice, config);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_has_secret_storage(alice->security));

	g_assert_true(lattice_config_set_boolean(config, "security.dehydrated_device", TRUE, &error));
	g_assert_no_error(error);
	TH_WAIT_UNTIL((state = lattice_security_center_get_dehydrated_state(alice->security)) == LATTICE_DEHYDRATED_FAILED ||
	              state == LATTICE_DEHYDRATED_NEEDS_KEY);
	th_spin(100);
	g_assert_false(json_object_has_member(server->dehydrated, TH_ALICE));

	RUN_OP(alice->security, lattice_security_center_unlock_async(alice->security, key, FALSE, NULL, op_done, &r_), ok,
	       &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	lattice_secret_free(key);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
	g_assert_true(json_object_has_member(server->dehydrated, TH_ALICE));

	party_free(alice);
	e2_server_free(server);
}

/*
 * The server does not hand out what the dehydrated device received: lattice
 * asks again later, without putting a new device in its place, which would
 * lose the keys.
 */
static void
test_rehydrate_again(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeConfig) bob_config = NULL;
	g_autoptr(LatticeChatController) controller = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *first_id = NULL;
	g_autofree gchar *pair = NULL;
	gchar *key;
	Party *alice;
	Party *bob;
	guint before;
	gboolean ok;

	g_setenv("LATTICE_TEST_REHYDRATE_RETRY_MS", "100", TRUE);
	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = dehydrating_config(TRUE);
	bob_config = dehydrating_config(FALSE);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	key = setup_recovery(alice);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
	first_id = g_strdup(json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
	                                                  "device_id"));
	party_free(alice);
	bob = party_login(server, bob_config, "bob", "battery staple", NULL);
	party_wait_ready(bob, E2_ROOM);
	TH_WAIT_UNTIL(g_list_model_get_n_items(lattice_security_center_get_devices(bob->security, TH_ALICE)) >= 1);
	th_spin(300);
	controller = party_controller(bob, E2_ROOM);
	g_assert_true(lattice_chat_controller_send_text(controller, "keep my key", NULL, &error));
	g_assert_no_error(error);
	pair = e2_pair(TH_ALICE, first_id);
	TH_WAIT_UNTIL(json_object_has_member(server->inbox, pair));

	server->events_down = TRUE;
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_NEEDS_KEY);
	before = th_count_prefix(server->th, "GET", E2_DEHYDRATED_PATH "/");
	RUN_OP(alice->security, lattice_security_center_unlock_async(alice->security, key, FALSE, NULL, op_done, &r_), ok,
	       &error);
	g_assert_no_error(error);
	g_assert_true(ok);
	lattice_secret_free(key);
	TH_WAIT_UNTIL(th_count_prefix(server->th, "GET", E2_DEHYDRATED_PATH "/") > before);
	th_spin(400);
	g_assert_null(find_body(alice, E2_ROOM, "keep my key"));
	g_assert_true(json_object_has_member(server->dehydrated, TH_ALICE));
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
	                                              "device_id"), ==, first_id);

	/* now it does */
	server->events_down = FALSE;
	TH_WAIT_UNTIL(find_body(alice, E2_ROOM, "keep my key") != NULL);
	TH_WAIT_UNTIL(lattice_security_center_get_dehydrated_state(alice->security) == LATTICE_DEHYDRATED_ACTIVE);
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(server->dehydrated, TH_ALICE),
	                                              "device_id"), !=, first_id);
	g_unsetenv("LATTICE_TEST_REHYDRATE_RETRY_MS");
	party_free(alice);
	party_free(bob);
	e2_server_free(server);
}

/*
 * Offline keys off: a second session of an account with recovery set up
 * must not say "keys are waiting on the server".  matrix-glib reports
 * NO_KEY there (a dehydrated device *may* exist); the line used to show
 * whatever the option said, telling a freshly verified session to
 * unlock with the recovery key (found in the Element interop run).
 */
static void
test_off_no_waiting_line(void)
{
	E2Server *server;
	g_autoptr(LatticeConfig) config = NULL;
	g_autofree gchar *summary = NULL;
	gchar *key;
	Party *alice;
	Party *alice2;

	server = e2_server_new();
	e2_create_room(server, E2_ROOM, both);
	config = dehydrating_config(FALSE);
	alice = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice, E2_ROOM);
	key = setup_recovery(alice);
	lattice_secret_free(key);
	party_free(alice);

	alice2 = party_login(server, config, "alice", "correct horse", NULL);
	party_wait_ready(alice2, E2_ROOM);
	th_spin(300);
	g_assert_cmpint(lattice_security_center_get_dehydrated_state(alice2->security), ==, LATTICE_DEHYDRATED_OFF);
	summary = lattice_security_center_dup_dehydrated_summary(alice2->security);
	g_assert_null(strstr(summary, "waiting"));
	party_free(alice2);
	e2_server_free(server);
}

/* The demo shows the feature on; signed out shows unavailable. */
static void
test_states(void)
{
	g_autoptr(LatticeConfig) config = NULL;
	g_autoptr(LatticeApp) app = NULL;
	LatticeSecurityCenter *demo;
	g_autofree gchar *summary = NULL;
	GEnumClass *klass;

	config = lattice_config_new();
	app = lattice_app_new(config);
	lattice_app_activate_demo(app);
	demo = lattice_app_get_security(app);
	g_assert_cmpint(lattice_security_center_get_dehydrated_state(demo), ==, LATTICE_DEHYDRATED_ACTIVE);
	summary = lattice_security_center_dup_dehydrated_summary(demo);
	g_assert_nonnull(strstr(summary, "On"));
	klass = g_type_class_ref(LATTICE_TYPE_DEHYDRATED_STATE);
	g_assert_nonnull(g_enum_get_value(klass, LATTICE_DEHYDRATED_FAILED));
	g_type_class_unref(klass);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/dehydrated/toggle", test_toggle);
	g_test_add_func("/dehydrated/rehydrate-offline-message", test_rehydrate_offline_message);
	g_test_add_func("/dehydrated/unlock-makes-device", test_unlock_makes_device);
	g_test_add_func("/dehydrated/rehydrate-again", test_rehydrate_again);
	g_test_add_func("/dehydrated/states", test_states);
	g_test_add_func("/dehydrated/off-no-waiting-line", test_off_no_waiting_line);
	return g_test_run();
}
