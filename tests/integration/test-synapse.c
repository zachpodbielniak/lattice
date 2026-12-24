/* test-synapse.c - lattice against a real Synapse: E2EE DM, SAS, media, edits, recovery
 *
 * Copyright (C) 2026 Zach Podbielniak
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * The opt-in integration test (`make test-integration`).  It is NOT part
 * of `make tests`: it needs a real homeserver, which
 * tools/lattice-integration.sh starts in a throwaway rootless podman
 * container bound to 127.0.0.1 and describes in the environment:
 *
 *   HS_URL                        http://127.0.0.1:<port> (anything else is refused)
 *   LATTICE_IT_SERVER_NAME        the homeserver's server_name (localhost-test)
 *   LATTICE_IT_ALICE_PASSWORD     password of @alice, registered by the script
 *   LATTICE_IT_BOB_PASSWORD       password of @bob
 *   LATTICE_IT_WAIT_SECONDS       how long any single wait may take (default 90)
 *
 * Without HS_URL the binary exits 77 (skipped).  It uses only the public
 * liblattice API (<lattice.h>), exactly as a frontend would: no
 * matrix-glib header, no private symbol.  Secrets stay in memory
 * (lattice_account_manager_use_memory_secrets()), so the developer's
 * keyring is never touched; the script points HOME and every XDG
 * directory at a scratch directory.
 *
 * The cases share one set of accounts and run in order; each one names
 * what it waits for, so a timeout says which step of the protocol hung:
 *
 *   /integration/sign-in              alice and bob sign in with password, crypto ready
 *   /integration/encrypted-dm         alice opens an encrypted DM, bob accepts the invite
 *   /integration/unverified-message   the unverified-session gate, then a message that decrypts as UNVERIFIED
 *   /integration/sas-verification     SAS between alice and bob; the emoji and decimals match
 *   /integration/verified-message     after SAS both directions decrypt as VERIFIED
 *   /integration/encrypted-image      an encrypted image, downloaded and decrypted by bob, bytes match
 *   /integration/image-burst          eight images sent at once, text between: each arrives intact
 *   /integration/edit-react-redact    edit, reaction and redaction seen by bob
 *   /integration/voice-message        a voice message (MSC3245) with duration and waveform, bytes match
 *   /integration/create-space         alice creates a space with the DM as its child
 *   /integration/recovery             alice sets up recovery (recovery key) and key backup
 *   /integration/second-device        alice signs in again, unlocks with the key, history decrypts
 *   /integration/logout               every session signs out
 */

#include <lattice.h>

#include <glib/gstdio.h>
#ifdef LATTICE_HAVE_PIXBUF
#include <gdk-pixbuf/gdk-pixbuf.h>
#endif
#include <string.h>

/* ── a secret prompt that answers with the account password (UIA) ────── */

#define IT_TYPE_PROMPT (it_prompt_get_type())
G_DECLARE_FINAL_TYPE(ItPrompt, it_prompt, IT, PROMPT, GObject)

struct _ItPrompt
{
	GObject  parent_instance;
	gchar   *answer;
	guint    asked;
};

static void it_prompt_iface_init(LatticeSecretPromptInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(ItPrompt, it_prompt, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(LATTICE_TYPE_SECRET_PROMPT, it_prompt_iface_init))

static void
it_prompt_finalize(
	GObject *object
){
	/* the answer is a password: wiped, not just freed */
	lattice_secret_free(IT_PROMPT(object)->answer);
	G_OBJECT_CLASS(it_prompt_parent_class)->finalize(object);
}

static void
it_prompt_class_init(
	ItPromptClass *klass
){
	G_OBJECT_CLASS(klass)->finalize = it_prompt_finalize;
}

static void
it_prompt_init(
	ItPrompt *self
){
}

static void
it_prompt_ask_async(
	LatticeSecretPrompt *prompt,
	const gchar         *title,
	const gchar         *description,
	gboolean             create,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	ItPrompt *self;
	GTask *task;

	self = IT_PROMPT(prompt);
	self->asked++;
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_return_pointer(task, g_strdup(self->answer), (GDestroyNotify)lattice_secret_free);
	g_object_unref(task);
}

static gchar *
it_prompt_ask_finish(
	LatticeSecretPrompt  *prompt,
	GAsyncResult         *result,
	GError              **error
){
	return g_task_propagate_pointer(G_TASK(result), error);
}

static void
it_prompt_iface_init(
	LatticeSecretPromptInterface *iface
){
	iface->ask_passphrase_async = it_prompt_ask_async;
	iface->ask_passphrase_finish = it_prompt_ask_finish;
}

/* ── shared state: the run's parameters and its sessions ────────────── */

/* One session: a manager (one "process"), its account and security center. */
typedef struct
{
	LatticeAccountManager *manager;
	LatticeAccount        *account;
	LatticeSecurityCenter *security;
	ItPrompt              *prompt;
	gchar                 *dir;
	gchar                 *user_id;
} Party;

static struct
{
	gchar                 *hs_url;
	gchar                 *server_name;
	gchar                 *alice_password;
	gchar                 *bob_password;
	gint64                 wait_us;
	LatticeConfig         *config;
	Party                 *alice;
	Party                 *bob;
	Party                 *alice2;
	gchar                 *room_id;
	LatticeChatController *alice_chat;
	LatticeChatController *bob_chat;
	gchar                 *recovery_key;
} it;

/*
 * IT_WAIT_UNTIL:
 * Runs the default main context until @cond holds.  Gives up after
 * LATTICE_IT_WAIT_SECONDS with a message naming @what, so a hang points at
 * the step of the protocol that never completed.
 */
#define IT_WAIT_UNTIL(cond, what) \
	G_STMT_START { \
		gint64 it_deadline_ = g_get_monotonic_time() + it.wait_us; \
		while (!(cond)) \
		{ \
			if (!g_main_context_iteration(NULL, FALSE)) \
				g_usleep(1000); \
			if (g_get_monotonic_time() >= it_deadline_) \
				g_error("integration: timed out after %" G_GINT64_FORMAT " s waiting for %s", \
				        it.wait_us / G_USEC_PER_SEC, (what)); \
		} \
	} G_STMT_END

/* Spins the main context for @ms milliseconds. */
static void
it_spin(
	guint ms
){
	gint64 until;

	until = g_get_monotonic_time() + (gint64)ms * 1000;
	while (g_get_monotonic_time() < until)
	{
		if (!g_main_context_iteration(NULL, FALSE))
			g_usleep(1000);
	}
}

/* A GAsyncReadyCallback that keeps the result in *@user_data. */
static void
it_store_result(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	*(GAsyncResult **)user_data = g_object_ref(result);
}

/* Waits for an it_store_result() slot to fill; returns the result (full). */
static GAsyncResult *
it_await(
	GAsyncResult **slot,
	const gchar   *what
){
	IT_WAIT_UNTIL(*slot != NULL, what);
	return g_steal_pointer(slot);
}

/* "@<localpart>:<server_name>" (newly allocated). */
static gchar *
it_user_id(
	const gchar *localpart
){
	return g_strdup_printf("@%s:%s", localpart, it.server_name);
}

/* ── sessions ────────────────────────────────────────────────────────── */

/* A failed action (an edit, a reaction, a send) goes to the test log. */
static void
on_action_failed(
	LatticeAccount *account,
	const gchar    *message,
	gpointer        user_data
){
	(void)user_data;
	g_message("integration: %s: action failed: %s", lattice_account_get_user_id(account), message);
}

/*
 * party_login:
 * A fresh manager with its own data directory and in-memory secret store,
 * signed in to the homeserver with @localpart and @password.  Every call
 * is a new device.
 */
static Party *
party_login(
	const gchar *localpart,
	const gchar *password
){
	Party *p;
	GAsyncResult *slot;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	p = g_new0(Party, 1);
	p->user_id = it_user_id(localpart);

	/* the manager: memory-only secrets, a private data directory */
	p->manager = lattice_account_manager_new(it.config);
	g_assert_cmpint(g_mkdir_with_parents(g_get_user_data_dir(), 0700), ==, 0);
	p->dir = g_build_filename(g_get_user_data_dir(), "it-XXXXXX", NULL);
	g_assert_nonnull(g_mkdtemp_full(p->dir, 0700));
	lattice_account_manager_set_data_dir(p->manager, p->dir);
	lattice_account_manager_use_memory_secrets(p->manager);
	p->prompt = g_object_new(IT_TYPE_PROMPT, NULL);
	p->prompt->answer = g_strdup(password);
	lattice_account_manager_set_secret_prompt(p->manager, LATTICE_SECRET_PROMPT(p->prompt));

	/* password sign-in; the first sync starts by itself */
	p->account = lattice_account_manager_new_account(p->manager, it.hs_url, &error);
	g_assert_no_error(error);
	g_assert_nonnull(p->account);
	slot = NULL;
	lattice_account_login_password_async(p->account, localpart, password, NULL, it_store_result, &slot);
	result = it_await(&slot, "the password sign-in");
	if (!lattice_account_login_finish(p->account, result, &error))
		g_error("integration: %s could not sign in: %s", p->user_id, error->message);
	g_assert_cmpstr(lattice_account_get_user_id(p->account), ==, p->user_id);
	g_signal_connect(p->account, "action-failed", G_CALLBACK(on_action_failed), NULL);
	p->security = lattice_account_get_security(p->account);
	g_assert_nonnull(p->security);

	/* the crypto machine must come up before anything else happens */
	IT_WAIT_UNTIL(lattice_security_center_get_crypto_state(p->security) == LATTICE_CRYPTO_STATE_READY,
	              "the crypto machine to become ready");
	g_assert_nonnull(lattice_security_center_get_device_id(p->security));
	return p;
}

/* Stops @p's manager and frees everything it held. */
static void
party_free(
	Party *p
){
	if (p == NULL)
		return;
	if (p->manager != NULL)
		lattice_account_manager_stop_all(p->manager);
	g_clear_object(&p->account);
	g_clear_object(&p->manager);
	g_clear_object(&p->prompt);
	g_free(p->dir);
	g_free(p->user_id);
	g_free(p);
}

/* A chat controller for @room_id attached to @p's account (full). */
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

/* How many sessions of @user_id @p knows. */
static guint
party_n_devices(
	Party       *p,
	const gchar *user_id
){
	return g_list_model_get_n_items(lattice_security_center_get_devices(p->security, user_id));
}

/* ── timeline lookups ────────────────────────────────────────────────── */

/* The row in @p's @room_id whose body is @body, or NULL (borrowed from the model). */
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

/* The row in @p's @room_id for @event_id, or NULL (borrowed from the model). */
static LatticeTimelineItem *
find_event(
	Party       *p,
	const gchar *room_id,
	const gchar *event_id
){
	GListModel *model;
	guint i;

	model = G_LIST_MODEL(lattice_account_get_timeline(p->account, room_id));
	for (i = 0; i < g_list_model_get_n_items(model); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(model, i);

		if (g_strcmp0(lattice_timeline_item_get_event_id(item), event_id) == 0)
			return item;
	}
	return NULL;
}

/* How many people reacted with @key on @item. */
static guint
reaction_count(
	LatticeTimelineItem *item,
	const gchar         *key
){
	GListModel *reactions;
	guint i;

	reactions = lattice_timeline_item_get_reactions(item);
	if (reactions == NULL)
		return 0;
	for (i = 0; i < g_list_model_get_n_items(reactions); i++)
	{
		g_autoptr(LatticeReaction) reaction = g_list_model_get_item(reactions, i);

		if (g_strcmp0(lattice_reaction_get_key(reaction), key) == 0)
			return lattice_reaction_get_count(reaction);
	}
	return 0;
}

/* TRUE once @p's own message @body has its server event id. */
static gboolean
own_sent(
	Party       *p,
	const gchar *body
){
	LatticeTimelineItem *item;

	item = find_body(p, it.room_id, body);
	return item != NULL && lattice_timeline_item_get_send_state(item) == LATTICE_SEND_STATE_SENT &&
	       lattice_timeline_item_get_event_id(item) != NULL;
}

/*
 * send_text:
 * Sends @text through @controller.  The unverified-session gate
 * (security.warn_unverified_devices) is answered "send anyway" once if
 * it asks; any other refusal fails the test.
 */
static void
send_text(
	LatticeChatController *controller,
	const gchar           *text
){
	g_autoptr(GError) error = NULL;

	if (lattice_chat_controller_send_text(controller, text, NULL, &error))
		return;
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(controller);
	if (!lattice_chat_controller_send_text(controller, text, NULL, &error))
		g_error("integration: sending \"%s\" failed: %s", text, error->message);
}

/*
 * find_body_with_history:
 * Like find_body(), but pages back through @p's history (up to @pages
 * pages) when the row is not in the loaded window.
 */
static LatticeTimelineItem *
find_body_with_history(
	Party       *p,
	const gchar *room_id,
	const gchar *body,
	guint        pages
){
	LatticeTimelineItem *item;
	guint i;

	for (i = 0; i <= pages; i++)
	{
		GAsyncResult *slot;
		g_autoptr(GAsyncResult) result = NULL;
		g_autoptr(GError) error = NULL;

		item = find_body(p, room_id, body);
		if (item != NULL || !lattice_account_can_load_older(p->account, room_id))
			return item;
		slot = NULL;
		lattice_account_load_older_async(p->account, room_id, 50, NULL, it_store_result, &slot);
		result = it_await(&slot, "older history");
		if (!lattice_account_load_older_finish(p->account, result, &error))
			g_error("integration: loading older history failed: %s", error->message);
	}
	return find_body(p, room_id, body);
}

/* ── the 1x1-ish PNG sent as an encrypted attachment ─────────────────── */

static const guint8 tiny_png[] = {
	0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d, 0x49, 0x48, 0x44, 0x52, 0x00, 0x00,
	0x00, 0x06, 0x00, 0x00, 0x00, 0x04, 0x08, 0x06, 0x00, 0x00, 0x00, 0xad, 0x04, 0x4e, 0x43, 0x00, 0x00, 0x00,
	0x24, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0x38, 0xc1, 0x20, 0xf7, 0x1f, 0x1b, 0x66, 0x38, 0xa1, 0x21,
	0xf7, 0x1f, 0x1b, 0x66, 0x38, 0x11, 0x20, 0xf7, 0x1f, 0x1b, 0x66, 0x38, 0x51, 0x21, 0xf7, 0x1f, 0x1b, 0x06,
	0x00, 0x80, 0x17, 0x33, 0x19, 0x68, 0x6b, 0x30, 0xb3, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45, 0x4e, 0x44, 0xae,
	0x42, 0x60, 0x82
};

#define BODY_UNVERIFIED  "hello bob, from an unverified session"
#define BODY_VERIFIED    "hello bob, now verified"
#define BODY_REPLY       "hello alice, verified too"
#define BODY_TARGET      "a message to edit, react to and delete"
#define BODY_EDITED      "a message that was edited"
#define BODY_RECOVERY    "written after recovery was set up"
#define REACTION_KEY     "\xf0\x9f\x91\x8d" /* thumbs up */
#define BODY_THREAD_ROOT "a message that starts a thread"
#define BODY_THREAD_REPLY "a reply inside the thread"
#define POLL_QUESTION    "Which release name?"

/* ── the cases ───────────────────────────────────────────────────────── */

/* alice and bob sign in with password; each gets a ready crypto machine. */
static void
test_sign_in(void)
{
	it.alice = party_login("alice", it.alice_password);
	it.bob = party_login("bob", it.bob_password);
	g_assert_cmpstr(lattice_security_center_get_device_id(it.alice->security), !=,
	                lattice_security_center_get_device_id(it.bob->security));
	g_assert_true(lattice_account_get_signed_in(it.alice->account));
	g_assert_true(lattice_account_get_signed_in(it.bob->account));
}

/* alice opens an encrypted DM with bob; bob accepts the invite; both see two members. */
static void
test_encrypted_dm(void)
{
	GAsyncResult *slot;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GAsyncResult) accepted = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(LatticeRoom) held = NULL;
	LatticeRoom *invite;
	LatticeRoom *room;

	g_assert_nonnull(it.alice);
	g_assert_nonnull(it.bob);

	/* alice creates the DM */
	slot = NULL;
	lattice_account_create_dm_async(it.alice->account, it.bob->user_id, TRUE, NULL, it_store_result, &slot);
	result = it_await(&slot, "the DM to be created");
	it.room_id = lattice_account_room_finish(it.alice->account, result, &error);
	if (it.room_id == NULL)
		g_error("integration: creating the DM failed: %s", error->message);

	/* bob sees the invite and accepts it */
	IT_WAIT_UNTIL((invite = lattice_account_get_room(it.bob->account, it.room_id)) != NULL &&
	              lattice_room_get_membership(invite) == LATTICE_MEMBERSHIP_INVITE,
	              "bob to receive the invite");
	held = g_object_ref(invite);
	slot = NULL;
	lattice_room_accept_invite_async(held, NULL, it_store_result, &slot);
	accepted = it_await(&slot, "bob to accept the invite");
	if (!lattice_room_action_finish(held, accepted, &error))
		g_error("integration: accepting the invite failed: %s", error->message);

	/* both sides: joined, two members, encrypted, a direct chat */
	IT_WAIT_UNTIL((room = lattice_account_get_room(it.bob->account, it.room_id)) != NULL &&
	              lattice_room_get_membership(room) == LATTICE_MEMBERSHIP_JOIN,
	              "bob's membership to become join");
	IT_WAIT_UNTIL((room = lattice_account_get_room(it.alice->account, it.room_id)) != NULL &&
	              lattice_room_get_joined_member_count(room) == 2,
	              "alice to see bob join");
	g_assert_true(lattice_room_get_encrypted(room));
	g_assert_true(lattice_room_get_is_direct(room));
	IT_WAIT_UNTIL(lattice_room_get_encrypted(lattice_account_get_room(it.bob->account, it.room_id)),
	              "bob to see the room as encrypted");

	/* each learns the other's session (device list tracking) */
	IT_WAIT_UNTIL(party_n_devices(it.alice, it.bob->user_id) >= 1, "alice to learn bob's session");
	IT_WAIT_UNTIL(party_n_devices(it.bob, it.alice->user_id) >= 1, "bob to learn alice's session");

	it.alice_chat = party_controller(it.alice, it.room_id);
	it.bob_chat = party_controller(it.bob, it.room_id);
}

/* The send gate asks first; the message then decrypts for bob, badged UNVERIFIED. */
static void
test_unverified_message(void)
{
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;

	g_assert_nonnull(it.alice_chat);

	/* security.warn_unverified_devices (on by default) holds the first send */
	g_assert_false(lattice_chat_controller_send_text(it.alice_chat, BODY_UNVERIFIED, NULL, &error));
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_assert_nonnull(lattice_chat_controller_get_unverified(it.alice_chat));
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(it.alice_chat);
	g_assert_true(lattice_chat_controller_send_text(it.alice_chat, BODY_UNVERIFIED, NULL, &error));
	g_assert_no_error(error);

	/* alice's own copy reaches the server */
	IT_WAIT_UNTIL(own_sent(it.alice, BODY_UNVERIFIED), "alice's first message to be sent");

	/* bob decrypts it; nobody verified anybody yet */
	IT_WAIT_UNTIL((item = find_body(it.bob, it.room_id, BODY_UNVERIFIED)) != NULL,
	              "bob to decrypt alice's first message");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_cmpstr(lattice_timeline_item_get_sender_id(item), ==, it.alice->user_id);
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_UNVERIFIED);
	g_assert_cmpint(lattice_security_center_get_user_trust(it.bob->security, it.alice->user_id), !=,
	                LATTICE_TRUST_LEVEL_VERIFIED);
}

/* Keeps the session bob's security center offers in *@user_data. */
static void
on_verification_requested(
	LatticeSecurityCenter      *center,
	LatticeVerificationSession *session,
	gpointer                    user_data
){
	g_set_object((LatticeVerificationSession **)user_data, session);
}

/* SAS through LatticeVerificationSession: request, accept, start, compare, confirm. */
static void
test_sas_verification(void)
{
	g_autoptr(LatticeVerificationSession) outgoing = NULL;
	g_autoptr(LatticeVerificationSession) incoming = NULL;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) emoji_a = NULL;
	g_auto(GStrv) emoji_b = NULL;
	g_auto(GStrv) names = NULL;
	const gchar *bob_device;
	gulong handler;
	guint a1;
	guint a2;
	guint a3;
	guint b1;
	guint b2;
	guint b3;

	g_assert_nonnull(it.room_id);
	handler = g_signal_connect(it.bob->security, "verification-requested",
	                           G_CALLBACK(on_verification_requested), &incoming);

	/* alice asks bob's session; bob accepts */
	bob_device = lattice_security_center_get_device_id(it.bob->security);
	outgoing = lattice_security_center_verify_device(it.alice->security, it.bob->user_id, bob_device, &error);
	g_assert_no_error(error);
	g_assert_nonnull(outgoing);
	g_assert_false(lattice_verification_session_get_incoming(outgoing));
	IT_WAIT_UNTIL(incoming != NULL, "bob to receive the verification request");
	g_assert_true(lattice_verification_session_get_incoming(incoming));
	g_assert_cmpstr(lattice_verification_session_get_other_user_id(incoming), ==, it.alice->user_id);
	g_assert_true(lattice_verification_session_accept(incoming, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_READY,
	              "the request to become ready");

	/* SAS: both sides end up with the same short authentication string */
	g_assert_true(lattice_verification_session_start_sas(outgoing, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_KEYS_EXCHANGED,
	              "the SAS key exchange");
	emoji_a = lattice_verification_session_get_emoji(outgoing);
	emoji_b = lattice_verification_session_get_emoji(incoming);
	names = lattice_verification_session_get_emoji_names(outgoing);
	g_assert_nonnull(emoji_a);
	g_assert_nonnull(emoji_b);
	g_assert_cmpuint(g_strv_length(emoji_a), ==, 7);
	g_assert_cmpuint(g_strv_length(names), ==, 7);
	if (!g_strv_equal((const gchar * const *)emoji_a, (const gchar * const *)emoji_b))
		g_error("integration: the SAS emoji differ between alice and bob");
	g_assert_true(lattice_verification_session_get_decimals(outgoing, &a1, &a2, &a3));
	g_assert_true(lattice_verification_session_get_decimals(incoming, &b1, &b2, &b3));
	g_assert_cmpuint(a1, ==, b1);
	g_assert_cmpuint(a2, ==, b2);
	g_assert_cmpuint(a3, ==, b3);

	/* the lists matched: both confirm, as a user comparing them would */
	g_assert_true(lattice_verification_session_confirm(outgoing, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_verification_session_confirm(incoming, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL(lattice_verification_session_get_state(outgoing) == LATTICE_VERIFICATION_STATE_DONE &&
	              lattice_verification_session_get_state(incoming) == LATTICE_VERIFICATION_STATE_DONE,
	              "both sides to finish the verification");

	/* each now trusts the other */
	IT_WAIT_UNTIL(lattice_security_center_get_user_trust(it.alice->security, it.bob->user_id) ==
	              LATTICE_TRUST_LEVEL_VERIFIED, "alice to trust bob");
	IT_WAIT_UNTIL(lattice_security_center_get_user_trust(it.bob->security, it.alice->user_id) ==
	              LATTICE_TRUST_LEVEL_VERIFIED, "bob to trust alice");
	g_signal_handler_disconnect(it.bob->security, handler);
}

/* After SAS, messages in both directions carry the VERIFIED badge. */
static void
test_verified_message(void)
{
	LatticeTimelineItem *item;

	g_assert_nonnull(it.alice_chat);
	send_text(it.alice_chat, BODY_VERIFIED);
	IT_WAIT_UNTIL((item = find_body(it.bob, it.room_id, BODY_VERIFIED)) != NULL,
	              "bob to decrypt alice's verified message");
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);

	send_text(it.bob_chat, BODY_REPLY);
	IT_WAIT_UNTIL((item = find_body(it.alice, it.room_id, BODY_REPLY)) != NULL,
	              "alice to decrypt bob's reply");
	g_assert_cmpint(lattice_timeline_item_get_verification(item), ==, LATTICE_VERIFICATION_VERIFIED);
}

/* An encrypted image: bob downloads and decrypts exactly what alice uploaded. */
static void
test_encrypted_image(void)
{
	g_autoptr(GBytes) original = NULL;
	g_autoptr(GBytes) expected = NULL;
	g_autoptr(GBytes) downloaded = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *mimetype = NULL;
	LatticeTimelineItem *item;
	GAsyncResult *slot;
	gboolean changed;

	g_assert_nonnull(it.alice_chat);

	/* what lattice will upload: the PNG after metadata stripping (a no-op here) */
	original = g_bytes_new_static(tiny_png, sizeof tiny_png);
	changed = FALSE;
	expected = lattice_media_strip_metadata(original, "image/png", &changed, &error);
	g_assert_no_error(error);
	g_assert_nonnull(expected);

	path = g_build_filename(g_get_tmp_dir(), "integration-pixel.png", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)tiny_png, sizeof tiny_png, NULL));
	if (!lattice_chat_controller_send_attachment(it.alice_chat, path, &error))
		g_error("integration: sending the attachment failed: %s", error->message);

	/* bob sees an encrypted image row */
	IT_WAIT_UNTIL((item = find_body(it.bob, it.room_id, "integration-pixel.png")) != NULL &&
	              lattice_timeline_item_get_media_mxc(item) != NULL,
	              "bob to receive the image");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_IMAGE);
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_true(g_str_has_prefix(lattice_timeline_item_get_media_mxc(item), "mxc://"));

	/* the original (not a thumbnail): decrypted and hash-checked by matrix-glib */
	slot = NULL;
	lattice_account_download_media_async(it.bob->account, lattice_timeline_item_get_media_mxc(item), 0, 0, NULL,
	                                     it_store_result, &slot);
	result = it_await(&slot, "bob's download of the image");
	downloaded = lattice_account_download_media_finish(it.bob->account, result, &mimetype, &error);
	if (downloaded == NULL)
		g_error("integration: downloading the image failed: %s", error->message);
	g_assert_cmpstr(mimetype, ==, "image/png");
	if (!g_bytes_equal(downloaded, expected))
		g_error("integration: the decrypted image differs from the upload (%" G_GSIZE_FORMAT " vs %"
		        G_GSIZE_FORMAT " bytes)", g_bytes_get_size(downloaded), g_bytes_get_size(expected));
	g_unlink(path);
}

#define IMAGE_BURST (8)

#ifdef LATTICE_HAVE_PIXBUF
/* A PNG of @w x @h noise seeded by @seed: every image of the burst differs. */
static GBytes *
burst_png(
	guint seed,
	gint  w,
	gint  h
){
	g_autoptr(GdkPixbuf) pixbuf = NULL;
	g_autoptr(GRand) rand = g_rand_new_with_seed(seed);
	g_autoptr(GError) error = NULL;
	gchar *buffer = NULL;
	gsize size = 0;
	guchar *pixels;
	gint rowstride;
	gint x;
	gint y;

	pixbuf = gdk_pixbuf_new(GDK_COLORSPACE_RGB, FALSE, 8, w, h);
	pixels = gdk_pixbuf_get_pixels(pixbuf);
	rowstride = gdk_pixbuf_get_rowstride(pixbuf);
	for (y = 0; y < h; y++)
		for (x = 0; x < w * 3; x++)
			pixels[y * rowstride + x] = (guchar)g_rand_int_range(rand, 0, 256);
	if (!gdk_pixbuf_save_to_buffer(pixbuf, &buffer, &size, "png", &error, NULL))
		g_error("integration: encoding a burst image failed: %s", error->message);
	return g_bytes_new_take(buffer, size);
}
#endif

/*
 * A burst: alice sends IMAGE_BURST different images one right after the
 * other, a text message between each, without waiting for any of them.
 * Bob must receive every one, each its own media, and decrypt exactly the
 * bytes alice's file held.
 */
static void
test_image_burst(void)
{
#ifdef LATTICE_HAVE_PIXBUF
	g_autoptr(GPtrArray) paths = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GPtrArray) expected = g_ptr_array_new_with_free_func((GDestroyNotify)g_bytes_unref);
	g_autoptr(GHashTable) seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autoptr(GError) error = NULL;
	guint i;

	g_assert_nonnull(it.alice_chat);
	for (i = 0; i < IMAGE_BURST; i++)
	{
		g_autoptr(GBytes) png = burst_png(1000 + i, 200 + (gint)i * 37, 150 + (gint)i * 23);
		g_autofree gchar *name = g_strdup_printf("integration-burst-%u.png", i);
		g_autofree gchar *path = g_build_filename(g_get_tmp_dir(), name, NULL);
		gboolean changed = FALSE;
		GBytes *clean;

		g_assert_true(g_file_set_contents(path, g_bytes_get_data(png, NULL), (gssize)g_bytes_get_size(png), NULL));
		clean = lattice_media_strip_metadata(png, "image/png", &changed, &error);
		g_assert_no_error(error);
		g_ptr_array_add(expected, clean);
		g_ptr_array_add(paths, g_steal_pointer(&path));
	}

	/* all at once: nothing waits for an upload before the next send */
	for (i = 0; i < IMAGE_BURST; i++)
	{
		g_autofree gchar *text = g_strdup_printf("burst text %u", i);
		g_autofree gchar *feedback = NULL;

		if (!lattice_chat_controller_send_attachment(it.alice_chat, g_ptr_array_index(paths, i), &error))
			g_error("integration: sending burst image %u failed: %s", i, error->message);
		if (!lattice_chat_controller_send_text(it.alice_chat, text, &feedback, &error))
			g_error("integration: sending burst text %u failed: %s", i, error->message);
	}

	for (i = 0; i < IMAGE_BURST; i++)
	{
		g_autofree gchar *name = g_strdup_printf("integration-burst-%u.png", i);
		g_autoptr(GBytes) downloaded = NULL;
		g_autoptr(GAsyncResult) result = NULL;
		g_autofree gchar *mimetype = NULL;
		LatticeTimelineItem *item;
		GAsyncResult *slot;
		const gchar *mxc;

		{
			gint64 until = g_get_monotonic_time() + 60 * G_USEC_PER_SEC;

			while ((item = find_body(it.bob, it.room_id, name)) == NULL && g_get_monotonic_time() < until)
				g_main_context_iteration(NULL, TRUE);
		}
		if (item == NULL)
			item = find_body_with_history(it.bob, it.room_id, name, 4);
		if (item == NULL)
		{
			GListModel *tl = G_LIST_MODEL(lattice_account_get_timeline(it.bob->account, it.room_id));
			guint k;

			for (k = 0; tl != NULL && k < g_list_model_get_n_items(tl); k++)
			{
				g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(tl, k);

				g_printerr("bob row %u: kind %d body \"%s\" mxc %s\n", k, lattice_timeline_item_get_kind(row),
				           lattice_timeline_item_get_body(row), lattice_timeline_item_get_media_mxc(row));
			}
			g_error("integration: bob never got burst image %u", i);
		}
		if (lattice_timeline_item_get_media_mxc(item) == NULL)
		{
			LatticeTimelineItem *mine = find_body(it.alice, it.room_id, name);

			g_printerr("bob's row: event %s mime %s size %" G_GINT64_FORMAT " %dx%d file %s\n",
			           lattice_timeline_item_get_event_id(item), lattice_timeline_item_get_media_mimetype(item),
			           (gint64)lattice_timeline_item_get_media_size(item), (gint)lattice_timeline_item_get_media_width(item),
			           (gint)lattice_timeline_item_get_media_height(item), lattice_timeline_item_get_media_filename(item));
			if (mine != NULL)
				g_printerr("alice's row: event %s txn %s state %d mxc %s mime %s err %s\n",
				           lattice_timeline_item_get_event_id(mine), lattice_timeline_item_get_txn_id(mine),
				           (gint)lattice_timeline_item_get_send_state(mine), lattice_timeline_item_get_media_mxc(mine),
				           lattice_timeline_item_get_media_mimetype(mine), lattice_timeline_item_get_send_error(mine));
		}
		if (lattice_timeline_item_get_media_mxc(item) == NULL)
			g_error("integration: burst image %u arrived without its media (kind %d)", i,
			        lattice_timeline_item_get_kind(item));
		mxc = lattice_timeline_item_get_media_mxc(item);
		if (g_hash_table_contains(seen, mxc))
			g_error("integration: burst image %u reuses the media of another image (%s)", i, mxc);
		g_hash_table_add(seen, g_strdup(mxc));
		slot = NULL;
		lattice_account_download_media_async(it.bob->account, mxc, 0, 0, NULL, it_store_result, &slot);
		result = it_await(&slot, "bob's download of a burst image");
		downloaded = lattice_account_download_media_finish(it.bob->account, result, &mimetype, &error);
		if (downloaded == NULL)
			g_error("integration: downloading burst image %u failed: %s", i, error->message);
		if (!g_bytes_equal(downloaded, g_ptr_array_index(expected, i)))
			g_error("integration: burst image %u differs from its file (%" G_GSIZE_FORMAT " vs %" G_GSIZE_FORMAT
			        " bytes)", i, g_bytes_get_size(downloaded),
			        g_bytes_get_size(g_ptr_array_index(expected, i)));
		g_unlink(g_ptr_array_index(paths, i));
	}
#else
	g_test_skip("needs gdk-pixbuf (PIXBUF=1)");
#endif
}

/* The newest voice row with its media, or NULL (the model keeps a reference). */
static LatticeTimelineItem *
newest_voice(
	GListModel *timeline
){
	guint i;

	for (i = g_list_model_get_n_items(timeline); i > 0; i--)
	{
		g_autoptr(LatticeTimelineItem) row = g_list_model_get_item(timeline, i - 1);

		if (lattice_timeline_item_get_is_voice(row) && lattice_timeline_item_get_media_mxc(row) != NULL)
			return row;
	}
	return NULL;
}

/* Whether the space @space_id lists @child (its m.space.child state). */
static gboolean
space_has_child(
	LatticeAccount *account,
	const gchar    *space_id,
	const gchar    *child
){
	LatticeRoom *space = lattice_account_get_room(account, space_id);
	g_auto(GStrv) children = (space != NULL) ? lattice_room_get_space_children(space) : NULL;

	return children != NULL && g_strv_contains((const gchar * const *)children, child);
}

/*
 * A voice message (MSC3245): alice sends an Ogg recording with its duration
 * and waveform into the encrypted DM; bob sees a voice row with both and
 * downloads the same bytes (an encrypted attachment).
 */
static void
test_voice_message(void)
{
	static const guint8 ogg[] = { 'O', 'g', 'g', 'S', 0, 2, 'i', 'n', 't', 'e', 'g', 'r', 'a', 't', 'i', 'o', 'n' };
	const guint16 waveform[] = { 0, 120, 480, 1024, 700, 300, 60 };
	g_autoptr(GBytes) sent = g_bytes_new_static(ogg, sizeof ogg);
	g_autoptr(GBytes) downloaded = NULL;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *mimetype = NULL;
	LatticeTimelineItem *item = NULL;
	const guint16 *wave;
	GAsyncResult *slot;
	GListModel *timeline;
	guint n = 0;

	g_assert_nonnull(it.alice_chat);
	path = g_build_filename(g_get_tmp_dir(), "integration-voice.ogg", NULL);
	g_assert_true(g_file_set_contents(path, (const gchar *)ogg, sizeof ogg, NULL));
	if (!lattice_chat_controller_send_voice(it.alice_chat, path, 4200, waveform, G_N_ELEMENTS(waveform), &error))
		g_error("integration: sending the voice message failed: %s", error->message);

	/* bob: a voice row with the duration and the waveform */
	timeline = G_LIST_MODEL(lattice_account_get_timeline(it.bob->account, it.room_id));
	IT_WAIT_UNTIL((item = newest_voice(timeline)) != NULL, "bob to receive the voice message");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_AUDIO);
	g_assert_true(lattice_timeline_item_get_encrypted(item));
	g_assert_cmpint(lattice_timeline_item_get_audio_duration(item), ==, 4200);
	wave = lattice_timeline_item_get_waveform(item, &n);
	g_assert_cmpuint(n, ==, G_N_ELEMENTS(waveform));
	g_assert_cmpuint(wave[3], ==, 1024);

	slot = NULL;
	lattice_account_download_media_async(it.bob->account, lattice_timeline_item_get_media_mxc(item), 0, 0, NULL,
	                                     it_store_result, &slot);
	result = it_await(&slot, "bob's download of the voice message");
	downloaded = lattice_account_download_media_finish(it.bob->account, result, &mimetype, &error);
	if (downloaded == NULL)
		g_error("integration: downloading the voice message failed: %s", error->message);
	/* the event says audio/ogg; the decrypted bytes are sniffed (application/ogg is fine) */
	g_assert_cmpstr(lattice_timeline_item_get_media_mimetype(item), ==, "audio/ogg");
	g_assert_true(g_bytes_equal(downloaded, sent));
	g_unlink(path);
}

/* alice creates a space holding the DM; it is listed as a space with that child. */
static void
test_create_space(void)
{
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *space_id = NULL;
	const gchar *rooms[2];
	LatticeRoomListItem *listed;
	GAsyncResult *slot;

	g_assert_nonnull(it.room_id);
	rooms[0] = it.room_id;
	rooms[1] = NULL;
	slot = NULL;
	lattice_account_create_space_async(it.alice->account, "Integration space", "made by test-synapse", FALSE, rooms,
	                                   NULL, it_store_result, &slot);
	result = it_await(&slot, "the space to be created");
	space_id = lattice_account_room_finish(it.alice->account, result, &error);
	if (space_id == NULL)
		g_error("integration: creating the space failed: %s", error->message);
	IT_WAIT_UNTIL((listed = lattice_room_list_model_lookup(lattice_account_get_rooms(it.alice->account), space_id))
	              != NULL && (lattice_room_list_item_get_flags(listed) & LATTICE_ROOM_FLAGS_SPACE) != 0,
	              "the space to be listed as a space");
	IT_WAIT_UNTIL(space_has_child(it.alice->account, space_id, it.room_id), "the space to list the DM as its child");
}

/* Edit, react and redact one message; bob sees each change in place. */
static void
test_edit_react_redact(void)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *event_id = NULL;
	LatticeTimelineItem *item;

	g_assert_nonnull(it.alice_chat);
	send_text(it.alice_chat, BODY_TARGET);
	IT_WAIT_UNTIL(own_sent(it.alice, BODY_TARGET), "the message to edit to be sent");
	event_id = g_strdup(lattice_timeline_item_get_event_id(find_body(it.alice, it.room_id, BODY_TARGET)));
	IT_WAIT_UNTIL(find_event(it.bob, it.room_id, event_id) != NULL, "bob to receive the message to edit");

	/* the edit replaces the body on bob's side, same row */
	g_assert_true(lattice_chat_controller_edit(it.alice_chat, event_id, BODY_EDITED, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL((item = find_event(it.bob, it.room_id, event_id)) != NULL &&
	              g_strcmp0(lattice_timeline_item_get_body(item), BODY_EDITED) == 0,
	              "bob to see the edit");
	g_assert_true(lattice_timeline_item_get_edited(item));

	/* a reaction */
	g_assert_true(lattice_chat_controller_toggle_reaction(it.alice_chat, event_id, REACTION_KEY, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL((item = find_event(it.bob, it.room_id, event_id)) != NULL &&
	              reaction_count(item, REACTION_KEY) == 1,
	              "bob to see the reaction");

	/* the redaction */
	g_assert_true(lattice_chat_controller_redact(it.alice_chat, event_id, NULL, &error));
	g_assert_no_error(error);
	IT_WAIT_UNTIL((item = find_event(it.bob, it.room_id, event_id)) != NULL &&
	              lattice_timeline_item_get_kind(item) == LATTICE_TIMELINE_ITEM_KIND_REDACTED,
	              "bob to see the redaction");
	g_assert_null(find_body(it.bob, it.room_id, BODY_EDITED));
}

/* One controller action that may meet the unverified-session gate. */
typedef gboolean (*ItSendFunc)(LatticeChatController *controller, gpointer data, GError **error);

/*
 * retry_unverified:
 * Runs @op once; if the unverified-session gate asks
 * (LATTICE_ERROR_NEEDS_CONFIRMATION), accepts it on @controller and runs
 * @op again.  Any other failure fails the test, naming @what.
 */
static void
retry_unverified(
	LatticeChatController *controller,
	ItSendFunc             op,
	gpointer               data,
	const gchar           *what
){
	g_autoptr(GError) error = NULL;

	if (op(controller, data, &error))
		return;
	g_assert_error(error, LATTICE_ERROR, LATTICE_ERROR_NEEDS_CONFIRMATION);
	g_clear_error(&error);
	lattice_chat_controller_accept_unverified(controller);
	if (!op(controller, data, &error))
		g_error("integration: %s failed: %s", what, error->message);
}

/* The thread @root_id as @p's account sees it, or NULL. */
static LatticeThread *
find_thread(
	Party       *p,
	const gchar *root_id
){
	return lattice_account_get_thread(p->account, it.room_id, root_id);
}

/* Whether @p's thread view of @root_id holds a row with @body. */
static gboolean
thread_has_body(
	Party       *p,
	const gchar *root_id,
	const gchar *body
){
	LatticeTimelineModel *timeline;
	guint i;

	timeline = lattice_account_get_thread_timeline(p->account, it.room_id, root_id);
	if (timeline == NULL)
		return FALSE;
	for (i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(timeline)); i++)
	{
		g_autoptr(LatticeTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(timeline), i);

		if (g_strcmp0(lattice_timeline_item_get_body(item), body) == 0)
			return TRUE;
	}
	return FALSE;
}

/* bob replies in a thread on alice's message; alice sees the summary and the reply in the thread view. */
static void
test_thread_reply(void)
{
	g_autofree gchar *root_id = NULL;
	g_autoptr(LatticeChatController) bob_thread = NULL;
	LatticeTimelineModel *bob_view;
	LatticeThread *thread;

	g_assert_nonnull(it.alice_chat);
	send_text(it.alice_chat, BODY_THREAD_ROOT);
	IT_WAIT_UNTIL(own_sent(it.alice, BODY_THREAD_ROOT), "the thread root to be sent");
	root_id = g_strdup(lattice_timeline_item_get_event_id(find_body(it.alice, it.room_id, BODY_THREAD_ROOT)));
	IT_WAIT_UNTIL(find_event(it.bob, it.room_id, root_id) != NULL, "bob to receive the thread root");

	/* bob's composer for the thread: its messages are m.thread replies */
	bob_view = lattice_account_get_thread_timeline(it.bob->account, it.room_id, root_id);
	g_assert_nonnull(bob_view);
	bob_thread = lattice_chat_controller_new(it.room_id, bob_view, NULL, NULL);
	lattice_chat_controller_set_thread_root(bob_thread, root_id);
	lattice_account_attach_controller(it.bob->account, bob_thread);
	send_text(bob_thread, BODY_THREAD_REPLY);

	/* alice: a thread with one reply, the reply in the thread view, not in the room */
	IT_WAIT_UNTIL((thread = find_thread(it.alice, root_id)) != NULL && lattice_thread_get_reply_count(thread) >= 1,
	              "alice to see the thread summary");
	IT_WAIT_UNTIL(thread_has_body(it.alice, root_id, BODY_THREAD_REPLY), "alice to see the reply in the thread");
	g_assert_null(find_body(it.alice, it.room_id, BODY_THREAD_REPLY));
	g_assert_cmpstr(lattice_thread_get_latest_preview(thread), !=, NULL);
}

/* alice's send_poll() as an ItSendFunc. */
static gboolean
it_send_poll(
	LatticeChatController  *controller,
	gpointer                data,
	GError                **error
){
	static const gchar *const answers[] = { "Aurora", "Basalt", "Cobalt", NULL };

	(void)data;
	return lattice_chat_controller_send_poll(controller, POLL_QUESTION, answers, LATTICE_POLL_KIND_DISCLOSED, 1,
	                                         error);
}

typedef struct
{
	const gchar *event_id;
	const gchar *answer_id;
} ItVote;

/* bob's vote_poll() as an ItSendFunc. */
static gboolean
it_vote(
	LatticeChatController  *controller,
	gpointer                data,
	GError                **error
){
	ItVote *vote;

	vote = data;
	return lattice_chat_controller_vote_poll(controller, vote->event_id, vote->answer_id, error);
}

/* alice's end_poll() as an ItSendFunc (@data: the poll's event id). */
static gboolean
it_end_poll(
	LatticeChatController  *controller,
	gpointer                data,
	GError                **error
){
	return lattice_chat_controller_end_poll(controller, data, error);
}

/* The poll row in @p's room whose question is POLL_QUESTION, or NULL. */
static LatticePoll *
find_poll(
	Party *p
){
	LatticeTimelineItem *item;

	item = find_body(p, it.room_id, POLL_QUESTION);
	if (item == NULL || lattice_timeline_item_get_kind(item) != LATTICE_TIMELINE_ITEM_KIND_POLL)
		return NULL;
	return lattice_timeline_item_get_poll(item);
}

/* The vote count of @poll's first answer. */
static guint
first_answer_count(
	LatticePoll *poll
){
	g_autoptr(LatticePollAnswer) answer = NULL;

	if (poll == NULL || g_list_model_get_n_items(lattice_poll_get_answers(poll)) == 0)
		return 0;
	answer = g_list_model_get_item(lattice_poll_get_answers(poll), 0);
	return lattice_poll_answer_get_count(answer);
}

/* alice starts a poll, bob votes, alice sees the tally; alice ends it, bob sees it ended. */
static void
test_poll_vote(void)
{
	g_autoptr(LatticePollAnswer) first = NULL;
	LatticePoll *poll;
	ItVote vote;

	g_assert_nonnull(it.alice_chat);
	g_assert_nonnull(it.bob_chat);
	retry_unverified(it.alice_chat, it_send_poll, NULL, "starting the poll");
	IT_WAIT_UNTIL((poll = find_poll(it.alice)) != NULL && lattice_poll_get_event_id(poll) != NULL &&
	              g_str_has_prefix(lattice_poll_get_event_id(poll), "$"),
	              "alice's poll to be sent");
	IT_WAIT_UNTIL((poll = find_poll(it.bob)) != NULL && lattice_poll_can_vote(poll), "bob to receive the poll");
	g_assert_cmpstr(lattice_poll_get_question(poll), ==, POLL_QUESTION);
	g_assert_cmpuint(g_list_model_get_n_items(lattice_poll_get_answers(poll)), ==, 3);

	first = g_list_model_get_item(lattice_poll_get_answers(poll), 0);
	vote.event_id = lattice_poll_get_event_id(poll);
	vote.answer_id = lattice_poll_answer_get_id(first);
	retry_unverified(it.bob_chat, it_vote, &vote, "voting");

	/* both see one vote for the first answer; bob's own selection is marked */
	IT_WAIT_UNTIL(first_answer_count(find_poll(it.alice)) == 1, "alice to see bob's vote");
	IT_WAIT_UNTIL(first_answer_count(find_poll(it.bob)) == 1 && lattice_poll_get_has_voted(find_poll(it.bob)),
	              "bob to see his own vote");

	/* the creator ends it; bob sees it ended and can no longer vote */
	poll = find_poll(it.alice);
	g_assert_true(lattice_poll_get_can_end(poll));
	retry_unverified(it.alice_chat, it_end_poll, (gpointer)lattice_poll_get_event_id(poll), "ending the poll");
	IT_WAIT_UNTIL(lattice_poll_get_ended(find_poll(it.bob)), "bob to see the poll ended");
	g_assert_false(lattice_poll_can_vote(find_poll(it.bob)));
}

/* alice sets up recovery with a recovery key; cross-signing and key backup come with it. */
static void
test_recovery(void)
{
	GAsyncResult *slot;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_nonnull(it.alice);
	IT_WAIT_UNTIL(lattice_security_center_get_cross_signing(it.alice->security) != LATTICE_CROSS_SIGNING_UNKNOWN,
	              "alice's cross-signing state");

	/* no passphrase: a recovery key, shown once; UIA asks the prompt for the password */
	slot = NULL;
	lattice_security_center_setup_recovery_async(it.alice->security, NULL, FALSE, NULL, it_store_result, &slot);
	result = it_await(&slot, "recovery to be set up");
	it.recovery_key = lattice_security_center_setup_recovery_finish(it.alice->security, result, &error);
	if (it.recovery_key == NULL)
		g_error("integration: setting up recovery failed: %s", error->message);
	g_assert_cmpuint(strlen(it.recovery_key), >, 40);
	g_assert_cmpint(lattice_security_center_get_cross_signing(it.alice->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_true(lattice_security_center_get_has_secret_storage(it.alice->security));
	IT_WAIT_UNTIL(lattice_security_center_get_key_backup(it.alice->security) == LATTICE_KEY_BACKUP_ENABLED,
	              "alice's key backup to be enabled");

	/* a message whose key goes to the backup; give the uploads a moment */
	send_text(it.alice_chat, BODY_RECOVERY);
	IT_WAIT_UNTIL(own_sent(it.alice, BODY_RECOVERY), "the post-recovery message to be sent");
	it_spin(3000);
}

/* A second session for alice: untrusted, unlocked with the recovery key, history decrypts. */
static void
test_second_device(void)
{
	GAsyncResult *slot;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	LatticeTimelineItem *item;
	guint attempt;

	g_assert_nonnull(it.recovery_key);
	it.alice2 = party_login("alice", it.alice_password);
	g_assert_cmpstr(lattice_security_center_get_device_id(it.alice2->security), !=,
	                lattice_security_center_get_device_id(it.alice->security));
	IT_WAIT_UNTIL(lattice_account_get_room(it.alice2->account, it.room_id) != NULL,
	              "the new session to see the DM");
	IT_WAIT_UNTIL(lattice_security_center_get_cross_signing(it.alice2->security) == LATTICE_CROSS_SIGNING_UNTRUSTED,
	              "the new session to see itself as unverified");
	g_assert_true(lattice_security_center_needs_verification(it.alice2->security));

	/* unlock: cross-signing secrets and the backup key out of secret storage, then restore */
	slot = NULL;
	lattice_security_center_unlock_async(it.alice2->security, it.recovery_key, FALSE, NULL, it_store_result, &slot);
	result = it_await(&slot, "the new session to unlock with the recovery key");
	if (!lattice_security_center_finish(it.alice2->security, result, &error))
		g_error("integration: unlocking with the recovery key failed: %s", error->message);
	g_assert_cmpint(lattice_security_center_get_cross_signing(it.alice2->security), ==, LATTICE_CROSS_SIGNING_TRUSTED);
	g_assert_false(lattice_security_center_needs_verification(it.alice2->security));
	g_assert_cmpint(lattice_security_center_get_key_backup(it.alice2->security), ==, LATTICE_KEY_BACKUP_ENABLED);

	/*
	 * History decrypts.  Uploads to the backup are asynchronous on alice's
	 * first session, so restore again (a few times) if a key is missing.
	 */
	for (attempt = 0; attempt < 5; attempt++)
	{
		if (find_body_with_history(it.alice2, it.room_id, BODY_RECOVERY, 4) != NULL &&
		    find_body_with_history(it.alice2, it.room_id, BODY_UNVERIFIED, 4) != NULL)
			break;
		g_test_message("history not decrypted yet; restoring the key backup again (attempt %u)", attempt + 1);
		it_spin(2000);
		g_clear_object(&result);
		slot = NULL;
		/* with the backup key the unlock brought, as the frontends do: the
		 * recovery key opens the secret storage, not the backup itself */
		lattice_security_center_restore_backup_async(it.alice2->security, NULL, NULL, it_store_result,
		                                             &slot);
		result = it_await(&slot, "the key backup restore");
		if (!lattice_security_center_finish(it.alice2->security, result, &error))
			g_error("integration: restoring the key backup failed: %s", error->message);
	}
	g_assert_cmpuint(lattice_security_center_get_restored_keys(it.alice2->security), >=, 1);
	IT_WAIT_UNTIL((item = find_body_with_history(it.alice2, it.room_id, BODY_RECOVERY, 4)) != NULL,
	              "the new session to decrypt the post-recovery message");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);
	IT_WAIT_UNTIL((item = find_body_with_history(it.alice2, it.room_id, BODY_UNVERIFIED, 4)) != NULL,
	              "the new session to decrypt the first message (sent before backup existed)");
	g_assert_cmpint(lattice_timeline_item_get_kind(item), ==, LATTICE_TIMELINE_ITEM_KIND_TEXT);

	/* the key has done its job: wipe it */
	lattice_secret_free(g_steal_pointer(&it.recovery_key));
}

/* Signs @p out (deleting local data) and waits for it. */
static void
party_logout(
	Party *p
){
	GAsyncResult *slot;
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;

	if (p == NULL || p->account == NULL)
		return;
	slot = NULL;
	lattice_account_logout_async(p->account, TRUE, NULL, it_store_result, &slot);
	result = it_await(&slot, "a sign-out");
	if (!lattice_account_logout_finish(p->account, result, &error))
		g_error("integration: %s could not sign out: %s", p->user_id, error->message);
	g_assert_false(lattice_account_get_signed_in(p->account));
}

/* Every session signs out. */
static void
test_logout(void)
{
	g_clear_object(&it.alice_chat);
	g_clear_object(&it.bob_chat);
	party_logout(it.alice2);
	party_logout(it.bob);
	party_logout(it.alice);
	g_clear_pointer(&it.alice2, party_free);
	g_clear_pointer(&it.bob, party_free);
	g_clear_pointer(&it.alice, party_free);
}

/* ── setup ───────────────────────────────────────────────────────────── */

/* A required environment variable, or a clear error. */
static gchar *
it_env(
	const gchar *name
){
	const gchar *value;

	value = g_getenv(name);
	if (value == NULL || *value == '\0')
		g_error("integration: %s is not set (run through tools/lattice-integration.sh)", name);
	return g_strdup(value);
}

/*
 * it_config_new:
 * The config every session shares: plain http to the loopback homeserver,
 * room keys shared with unverified sessions too (so the first message
 * decrypts before SAS), and no image recompression (so the downloaded
 * bytes can be compared with the upload).  Everything else keeps the
 * secure defaults, including the unverified-session send gate.
 */
static LatticeConfig *
it_config_new(void)
{
	LatticeConfig *config;
	g_autoptr(GError) error = NULL;

	config = lattice_config_new();
	g_assert_true(lattice_config_set_boolean(config, "matrix.allow_insecure_loopback", TRUE, &error));
	g_assert_no_error(error);
	g_assert_true(lattice_config_set_string(config, "security.share_keys_with", "all", &error));
	g_assert_no_error(error);
	g_assert_true(lattice_config_set_boolean(config, "media.compress_images", FALSE, &error));
	g_assert_no_error(error);
	return config;
}

int
main(
	int    argc,
	char **argv
){
	const gchar *wait;
	gint status;

	g_test_init(&argc, &argv, NULL);

	/* without a homeserver there is nothing to test: skip (automake's 77) */
	if (g_getenv("HS_URL") == NULL)
	{
		g_printerr("test-synapse: HS_URL is not set; run `make test-integration` (skipped)\n");
		return 77;
	}
	it.hs_url = it_env("HS_URL");

	/* loopback only: this binary never signs in anywhere real */
	if (!g_str_has_prefix(it.hs_url, "http://127.0.0.1:"))
		g_error("integration: refusing HS_URL %s: only http://127.0.0.1:<port> is allowed", it.hs_url);
	it.server_name = it_env("LATTICE_IT_SERVER_NAME");
	it.alice_password = it_env("LATTICE_IT_ALICE_PASSWORD");
	it.bob_password = it_env("LATTICE_IT_BOB_PASSWORD");
	wait = g_getenv("LATTICE_IT_WAIT_SECONDS");
	it.wait_us = (gint64)((wait != NULL && g_ascii_strtoull(wait, NULL, 10) > 0) ?
	                      g_ascii_strtoull(wait, NULL, 10) : 90) * G_USEC_PER_SEC;
	it.config = it_config_new();

	g_test_add_func("/integration/sign-in", test_sign_in);
	g_test_add_func("/integration/encrypted-dm", test_encrypted_dm);
	g_test_add_func("/integration/unverified-message", test_unverified_message);
	g_test_add_func("/integration/sas-verification", test_sas_verification);
	g_test_add_func("/integration/verified-message", test_verified_message);
	g_test_add_func("/integration/encrypted-image", test_encrypted_image);
	g_test_add_func("/integration/image-burst", test_image_burst);
	g_test_add_func("/integration/edit-react-redact", test_edit_react_redact);
	g_test_add_func("/integration/thread-reply", test_thread_reply);
	g_test_add_func("/integration/poll-vote", test_poll_vote);
	g_test_add_func("/integration/voice-message", test_voice_message);
	g_test_add_func("/integration/create-space", test_create_space);
	g_test_add_func("/integration/recovery", test_recovery);
	g_test_add_func("/integration/second-device", test_second_device);
	g_test_add_func("/integration/logout", test_logout);
	status = g_test_run();

	/* whatever ran, nothing secret outlives the run */
	if (it.recovery_key != NULL)
		lattice_secret_free(g_steal_pointer(&it.recovery_key));
	lattice_secret_free(g_steal_pointer(&it.alice_password));
	lattice_secret_free(g_steal_pointer(&it.bob_password));
	g_clear_object(&it.alice_chat);
	g_clear_object(&it.bob_chat);
	g_clear_pointer(&it.alice2, party_free);
	g_clear_pointer(&it.bob, party_free);
	g_clear_pointer(&it.alice, party_free);
	g_clear_object(&it.config);
	g_free(it.room_id);
	g_free(it.server_name);
	g_free(it.hs_url);
	return status;
}
